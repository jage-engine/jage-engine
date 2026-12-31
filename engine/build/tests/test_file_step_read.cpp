#include <atomic>
#include <cstdio>
#include <memory>
#include <utility>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

std::string make_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(p::join(root, "csharp")));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"),
                             "{\"platform\": \"" + b::host_platform() +
                                 "\", \"graphics\": \"none\", \"commit\": \"" + b::engine_commit_name() +
                                 "\", \"version\": \"" + b::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player"), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(root, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    return root;
}

void write_two_scenes(const std::string& root, const std::string& tag) {
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(root, error));
    for (const char* name : {"main", "second"}) {
        sc::Document doc;
        doc.set_name(std::string(name) + "-" + tag);
        doc.create(std::string(name) + "-" + tag, sc::LocalId{});
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.save_document(name, doc, issues, error));
    }
}

void setup_two_scene_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "ConcurrentSave", error));
    {
        sc::Project project;
        JAGE_CHECK(project.open(root, error));
        sc::Document second;
        second.set_name("second-v1");
        second.create("second-v1", sc::LocalId{});
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.add_document("second", "scene", false, false, &error) && project.save(error));
        JAGE_CHECK(project.save_document("second", second, issues, error));
    }
    write_two_scenes(root, "v1");
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
}

void write_kept_entry(const std::string& root, const std::string& id, const std::string& state, bool leave_open) {
    const std::string kept = p::join(root, "cache/recovery/kept");
    const std::string entry = p::join(kept, id);
    JAGE_CHECK(p::create_directories(entry));
    JAGE_CHECK(p::write_text(p::join(entry, "state.json"),
                             "{\"document\": \"scenes/main\", \"what\": \"Save scenes\", \"kept_wall_ns\": 1}\n"));
    JAGE_CHECK(p::write_text(p::join(entry, "journal.json"),
                             "{\"version\": 1, \"state\": \"" + state + "\", \"owner\": \"1-1\", "
                             "\"steps\": [{\"kind\": \"write\", \"path\": \"scenes/main/scene.json\"}, "
                             "{\"kind\": \"write\", \"path\": \"scenes/second/scene.json\"}]}\n"));
    if (leave_open) {
        JAGE_CHECK(p::create_directories(p::join(kept, "open")));
        JAGE_CHECK(p::write_text(p::join(p::join(kept, "open"), id), ""));
    }
}

bool built_scenes_have_tag(const std::string& out_dir, const std::string& want_tag) {
    b::Content c;
    std::string error;
    if (!c.open(out_dir, b::trusted_manifest_key(), error)) return false;
    const std::string mount_root = p::join(out_dir, "mounted-check");
    c.mount(mount_root);
    std::vector<sc::Issue> main_issues, second_issues;
    sc::Document main_doc, second_doc;
    if (!main_doc.load(p::join(mount_root, "scenes/main"), main_issues) ||
        !second_doc.load(p::join(mount_root, "scenes/second"), second_issues)) {
        return false;
    }
    const std::string want_main = "main-" + want_tag;
    const std::string want_second = "second-" + want_tag;
    return main_doc.name() == want_main && main_doc.find_name(want_main) != nullptr &&
           second_doc.name() == want_second && second_doc.find_name(want_second) != nullptr;
}

int file_step_child(const char* role, const char* root) {
    namespace ed = jage::editor;
    const auto signal_parent = [](const char* message) {
        std::puts(message);
        std::fflush(stdout);
        char line[16];
        (void)std::fgets(line, sizeof line, stdin);
    };
    ed::FileTransactionHost host;
    host.kept = p::join(root, "cache/recovery/kept");
    if (std::string_view(role) == "reader") {
        p::FileLock probe;
        if (!probe.acquire_shared(p::join(host.kept, "running.lock"))) return 1;
        signal_parent("holding");
        return 0;
    }
    host.root = std::make_shared<const p::ResolvedRoot>(root);
    ed::FilePlan plan("Save main");
    plan.write("scenes/main/value.txt", "saved");
    plan.passing = true;
    ed::FileResult result;
    const auto run = ed::FileRun::begin(host, std::move(plan), result);
    if (!run) return 2;
    ed::set_file_fault([&](std::string_view stage) {
        if (stage == "lock busy") signal_parent("blocked");
        return ed::FileFault::None;
    });
    run->files();
    ed::set_file_fault({});
    signal_parent("holding");
    (void)run->end(result);
    return result.ok ? 0 : 3;
}

}  // namespace

extern int (*step_child)(const char*, const char*);
[[maybe_unused]] static const bool g_step_child = (step_child = &file_step_child, true);

JAGE_TEST(file_step_read, two_build_readers_share_the_probe_but_a_writer_stops_the_read) {
    jage::test::TempDir td("build-step-readers");
    const std::string root = td.child("proj"), kept = p::join(root, "cache/recovery/kept"), path = p::join(kept, "running.lock");
    setup_two_scene_project(root);
    const std::string old_scene = p::join(root, "scenes/old");
    JAGE_CHECK(p::create_directories(kept) && p::create_directories(old_scene));
    JAGE_CHECK(p::write_text(path, "2\n3.1\n1-1.1\nSave old") && p::remove_directory(old_scene));
    sc::FileStepSnapshot snapshot;
    std::string error;
    std::vector<std::string> changed;
    JAGE_CHECK(sc::begin_project_read(root, snapshot, error, 0));

    constexpr int timeout = 60'000;
    p::Process reader, writer;
    const std::string_view read_args[] = {"file-step", "reader", root}, write_args[] = {"file-step", "writer", root};
    std::string reply;
    JAGE_CHECK(reader.start(p::ProgramClass::Engine, p::executable_path(), read_args) && reader.read_until(reply, "holding", timeout));
    reply.clear();
    JAGE_CHECK(writer.start(p::ProgramClass::Engine, p::executable_path(), write_args) && writer.read_until(reply, "blocked", timeout));
    const bool clean = sc::end_project_read(snapshot, changed, error);
    if (!clean) std::printf("    second reader: %s\n", error.c_str());
    JAGE_CHECK(clean && error.find("Save old") == std::string::npos && changed.empty());
    JAGE_CHECK(sc::begin_project_read(root, snapshot, error, 0));
    reader.close_stdin();
    JAGE_CHECK(reader.wait(timeout) == 0);

    reply.clear();
    JAGE_CHECK(writer.write("go\n") && writer.read_until(reply, "holding", timeout));
    const sc::FileStepNow now = sc::file_step_now(root);
    JAGE_CHECK(now.running && now.process == writer.pid());
    const std::string source = "process " + std::to_string(writer.pid()) + ", started ";
    JAGE_CHECK(!sc::end_project_read(snapshot, changed, error) && error.find(source) != std::string::npos && error.find("Save main") != std::string::npos);
    sc::FileStepSnapshot refused;
    JAGE_CHECK(!sc::begin_project_read(root, refused, error, 0) && error.find(source) != std::string::npos);
    writer.close_stdin();
    JAGE_CHECK(writer.wait(timeout) == 0);
    std::string saved;
    JAGE_CHECK(p::read_text(p::join(root, "scenes/main/value.txt"), saved) && saved == "saved");
    JAGE_CHECK(!sc::end_project_read(snapshot, changed, error) && error.find(source) != std::string::npos);
    JAGE_CHECK(sc::begin_project_read(root, snapshot, error, 0) && sc::end_project_read(snapshot, changed, error));
}

JAGE_TEST(file_step_read, build_in_second_process_during_held_save_waits_and_packs_consistent_after_state) {
    jage::test::TempDir td("build-held-save");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out = p::join(td.path(), "out");
    setup_two_scene_project(root);

    // Hold a living save open in this process while a second process runs jage build.
    const std::string kept = p::join(root, "cache/recovery/kept");
    JAGE_CHECK(p::create_directories(p::join(kept, "open")));
    p::FileLock running;
    JAGE_CHECK(running.acquire(p::join(kept, "running.lock")));
    write_kept_entry(root, "1000-1-0001", "running", true);

    std::atomic<bool> save_released{false};
    std::thread releaser([&] {
        p::sleep_ns(250'000'000);
        // Write only one scene first, sleep, then write the second before unlocking so any unsynchronised read would mix v1 and v2.
        {
            sc::Project project;
            std::string err;
            if (project.open(root, err)) {
                sc::Document doc;
                doc.set_name("main-v2");
                doc.create("main-v2", sc::LocalId{});
                std::vector<sc::Issue> issues;
                (void)project.save_document("main", doc, issues, err);
            }
        }
        p::sleep_ns(120'000'000);
        {
            sc::Project project;
            std::string err;
            if (project.open(root, err)) {
                sc::Document doc;
                doc.set_name("second-v2");
                doc.create("second-v2", sc::LocalId{});
                std::vector<sc::Issue> issues;
                (void)project.save_document("second", doc, issues, err);
            }
        }
        write_kept_entry(root, "1000-1-0001", "done", false);
        (void)p::remove_file(p::join(p::join(kept, "open"), "1000-1-0001"));
        save_released.store(true, std::memory_order_release);
        running.release();
    });

    p::ProcessResult pr;
    const std::string platform = b::host_platform();
    const std::string_view args[] = {"build", root, "--platform", platform, "--out", out, "--runtime", runtime};
    const bool built = jage::test::run_process(JAGE_CLI_BINARY, args, pr, 0);
    releaser.join();
    JAGE_CHECK(built && save_released.load(std::memory_order_acquire));
    JAGE_CHECK(built_scenes_have_tag(out, "v2"));
}

JAGE_TEST(file_step_read, build_after_kill_inside_save_fails_immediately_and_names_the_step) {
    jage::test::TempDir td("build-dead-save");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out = p::join(td.path(), "out-dead");
    setup_two_scene_project(root);

    // Dead save: open mark left behind with running.lock released.
    write_kept_entry(root, "2000-9-0001", "running", true);

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!b::build_project(o, r, error));
    constexpr std::string_view kDead = "\"Save scenes\" was not finished when its process ended";
    JAGE_CHECK(error.find(kDead) != std::string::npos);
    JAGE_CHECK(error.find("jage edit") != std::string::npos);
    JAGE_CHECK(!p::exists(out));

    p::ProcessResult pr;
    const std::string_view args[] = {"build", root, "--platform", o.platform, "--out", out, "--runtime", runtime};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, pr, 1));
    JAGE_CHECK(pr.stdout_text.find(kDead) != std::string::npos);
    JAGE_CHECK(!p::exists(out));
}

JAGE_TEST(file_step_read, save_during_running_build_never_waits_and_build_rereads_consistent_after_state) {
    jage::test::TempDir td("build-mid-save");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out = p::join(td.path(), "out-mid");
    setup_two_scene_project(root);

    // On attempt 1 right after collect() read v1, simulate an editor save without blocking: it must acquire running.lock at once.
    int calls = 0;
    bool save_lock_free = false;
    b::detail::set_after_collect_hook([&] {
        if (++calls != 1) return;
        const std::string kept = p::join(root, "cache/recovery/kept");
        JAGE_CHECK(p::create_directories(kept));
        p::FileLock lock;
        bool busy = false;
        save_lock_free = lock.acquire(p::join(kept, "running.lock"), &busy) && !busy;
        write_two_scenes(root, "v2");
        write_kept_entry(root, "3000-1-0001", "done", false);
        lock.release();
    });

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    const bool built = b::build_project(o, r, error);
    b::detail::set_after_collect_hook({});

    JAGE_CHECK(built);
    JAGE_CHECK(save_lock_free);
    JAGE_CHECK(calls == 2);  // attempt 1 saw the save at end_project_read and retried cleanly on attempt 2
    JAGE_CHECK(built_scenes_have_tag(out, "v2"));
}

JAGE_TEST(file_step_read, repeated_concurrent_saves_fail_before_writing_out_naming_changed_documents) {
    jage::test::TempDir td("build-busy-saves");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out = p::join(td.path(), "out-busy");
    setup_two_scene_project(root);

    int calls = 0;
    b::detail::set_after_collect_hook([&] {
        ++calls;
        write_kept_entry(root, "4000-1-000" + std::to_string(calls), "done", false);
    });

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    const bool built = b::build_project(o, r, error);
    b::detail::set_after_collect_hook({});

    JAGE_CHECK(!built);
    JAGE_CHECK(calls == 3);
    JAGE_CHECK(error.find("scenes/main/scene.json") != std::string::npos);
    JAGE_CHECK(error.find("scenes/second/scene.json") != std::string::npos);
    JAGE_CHECK(!p::exists(out));
}
