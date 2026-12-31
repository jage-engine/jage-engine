#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

void write_kept_step(const std::string& project_root, const std::string& id, const std::string& state,
                     const std::string& document, const std::string& what, const std::vector<std::string>& paths, bool leave_open) {
    const std::string kept = p::join(project_root, "cache/recovery/kept");
    const std::string entry = p::join(kept, id);
    JAGE_CHECK(p::create_directories(entry));
    JAGE_CHECK(p::write_text(p::join(entry, "state.json"),
                             "{\"document\": \"" + document + "\", \"what\": \"" + what + "\", \"kept_wall_ns\": 100}\n"));
    std::string steps = "[";
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (i > 0) steps += ", ";
        steps += "{\"kind\": \"write\", \"path\": \"" + paths[i] + "\"}";
    }
    steps += "]";
    JAGE_CHECK(p::write_text(p::join(entry, "journal.json"),
                             "{\"version\": 1, \"state\": \"" + state + "\", \"owner\": \"1-1\", \"steps\": " + steps + "}\n"));
    if (leave_open) {
        JAGE_CHECK(p::create_directories(p::join(kept, "open")));
        JAGE_CHECK(p::write_text(p::join(p::join(kept, "open"), id), ""));
    }
}

}  // namespace

JAGE_TEST(file_steps, begin_waits_for_living_step_and_fails_immediately_for_dead_step) {
    jage::test::TempDir td("scene-file-steps");
    const std::string root = p::join(td.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "StepTest", error));
    const std::string kept = p::join(root, "cache/recovery/kept");
    JAGE_CHECK(p::create_directories(p::join(kept, "open")));

    // Dead step: open mark present while running.lock is not held -> fails immediately naming the entry and recovery step.
    write_kept_step(root, "100-1-0001", "running", "scenes/main", "Save main", {"scenes/main/scene.json"}, true);
    sc::FileStepSnapshot snap;
    JAGE_CHECK(!sc::begin_project_read(root, snap, error, 5'000));
    JAGE_CHECK(error.find("\"Save main\" was not finished when its process ended") != std::string::npos);
    JAGE_CHECK(error.find("jage edit") != std::string::npos);
    // marks that cannot be read are no missing ones
    JAGE_CHECK(p::write_text(p::join(kept, "open/100-1-0002"), ""));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/kept/open"); });
    const bool cut = sc::begin_project_read(root, snap, error, 5'000);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!cut && error.find("cannot be read to its end") != std::string::npos && p::remove_file(p::join(kept, "open/100-1-0002")));
    JAGE_CHECK(p::remove_file(p::join(p::join(kept, "open"), "100-1-0001")));

    // Living step: running.lock held with open mark, released by writer thread after 120 ms -> reader waits and succeeds.
    p::FileLock running;
    JAGE_CHECK(running.acquire(p::join(kept, "running.lock")));
    write_kept_step(root, "200-1-0002", "running", "scenes/main", "Save main", {"scenes/main/scene.json"}, true);
    std::atomic<bool> released{false};
    std::thread writer([&] {
        p::sleep_ns(120'000'000);
        write_kept_step(root, "200-1-0002", "done", "scenes/main", "Save main", {"scenes/main/scene.json"}, false);
        (void)p::remove_file(p::join(p::join(kept, "open"), "200-1-0002"));
        released.store(true, std::memory_order_release);
        running.release();
    });
    error.clear();
    const bool ok = sc::begin_project_read(root, snap, error, 5'000);
    writer.join();
    JAGE_CHECK(ok && released.load(std::memory_order_acquire));
    JAGE_CHECK(snap.entries.size() == 2);
}

// Bug: a journal that could not be looked at passed for a step that had changed nothing, and a build or a play read files that were half changed.
JAGE_TEST(file_steps, an_open_step_whose_journal_cannot_be_looked_at_refuses_the_read) {
#if defined(_WIN32)
    std::printf("    skipped: made with a link that leads to itself, which only POSIX follows by itself\n");
#else
    jage::test::TempDir td("scene-file-steps-look");
    const std::string root = p::join(td.path(), "proj"), entry = p::join(root, "cache/recovery/kept/100-1-0001"), away = p::join(td.path(), "entry");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "StepLook", error));
    write_kept_step(root, "100-1-0001", "running", "scenes/main", "Save main", {"scenes/main/scene.json"}, true);
    JAGE_CHECK(p::rename(entry, away) && p::create_directory_link(entry, entry));
    sc::FileStepSnapshot snap;
    error.clear();
    JAGE_CHECK(!sc::begin_project_read(root, snap, error, 5'000));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find(p::join(entry, "journal.json") + " cannot be read now") != std::string::npos);
#endif
}

JAGE_TEST(file_steps, end_detects_concurrent_save_and_save_never_waits_for_reader) {
    jage::test::TempDir td("scene-file-steps-end");
    const std::string root = p::join(td.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "StepEnd", error));

    sc::FileStepSnapshot snap;
    JAGE_CHECK(sc::begin_project_read(root, snap, error, 1'000));

    // A save starts while the reader is active: acquiring running.lock must succeed immediately with zero wait.
    const std::string kept = p::join(root, "cache/recovery/kept");
    JAGE_CHECK(p::create_directories(kept));
    p::FileLock save_lock;
    bool busy = false;
    JAGE_CHECK(save_lock.acquire(p::join(kept, "running.lock"), &busy) && !busy);
    write_kept_step(root, "300-2-0003", "done", "scenes/main", "Save main", {"scenes/main/entities.json", "scenes/other/entities.json"}, false);
    save_lock.release();

    std::vector<std::string> changed;
    bool dead_step = false;
    JAGE_CHECK(!sc::end_project_read(snap, changed, error, &dead_step));
    JAGE_CHECK(!dead_step);
    JAGE_CHECK(error.find("scenes/main/entities.json") != std::string::npos);
    JAGE_CHECK(error.find("scenes/other/entities.json") != std::string::npos);
    JAGE_CHECK(changed.size() >= 2);
}

// Bug: a save that began and ended within one read leaves no entry behind, so the read passed as whole.
JAGE_TEST(file_steps, a_step_that_passes_whole_within_a_read_is_noticed) {
    jage::test::TempDir td("scene-file-steps-whole");
    const std::string root = p::join(td.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "StepWhole", error));
    const std::string kept = p::join(root, "cache/recovery/kept");
    JAGE_CHECK(p::create_directories(kept));
    sc::FileStepSnapshot snap;
    JAGE_CHECK(sc::begin_project_read(root, snap, error, 1'000));
    std::vector<std::string> changed;
    JAGE_CHECK(sc::end_project_read(snap, changed, error));
    {
        p::FileLock step;
        JAGE_CHECK(step.acquire(p::join(kept, "running.lock")) && step.write_note("1\n1704067200000000000.1\n\nSave"));
        const sc::FileStepNow now = sc::file_step_now(root);
        JAGE_CHECK(now.elsewhere() && now.process == 1 && now.title == "Save");
    }
    JAGE_CHECK(!sc::end_project_read(snap, changed, error) && error.find("(Save) (process 1, started 2024-01-01T00:00:00Z)") != std::string::npos && !sc::file_step_now(root).running);
}

JAGE_TEST(file_steps, a_short_exclusive_probe_by_an_older_reader_leaves_the_read_intact) {
    jage::test::TempDir td("scene-step-probe");
    const std::string kept = td.child("cache/recovery/kept"), path = p::join(kept, "running.lock");
    JAGE_CHECK(p::create_directories(kept) && p::write_text(path, "2\n3.1\n1-1.1\nSave old"));
    sc::FileStepSnapshot snapshot;
    std::string error;
    std::vector<std::string> changed;
    JAGE_CHECK(sc::begin_project_read(td.path(), snapshot, error, 0));
    p::FileLock probe;
    JAGE_CHECK(probe.acquire(path));
    std::atomic<bool> ready{false};
    std::thread release([&] {
        ready.store(true);
        ready.notify_one();
        p::sleep_ns(1'000'000);
        probe.release();
    });
    ready.wait(false);
    const bool clean = sc::end_project_read(snapshot, changed, error);
    release.join();
    JAGE_CHECK(clean && changed.empty());
    JAGE_CHECK(probe.acquire(path));
    JAGE_CHECK(!sc::end_project_read(snapshot, changed, error));
}
