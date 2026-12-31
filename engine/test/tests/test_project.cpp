#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "jage/platform/file.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace t = jage::test;

JAGE_TEST(project, a_copy_leaves_out_another_players_hold_lock_and_every_per_process_file) {
    const jage::test::TempDir dir_tmp("project-copy", false);
    const std::string& dir = dir_tmp.path();
    const std::string src = p::join(dir, "project"), dst = p::join(dir, "copy");
    JAGE_CHECK(p::create_directories(p::join(src, "cache/derived")) && p::create_directories(p::join(src, "assets/sub")) && p::create_directories(p::join(src, "builds")));
    JAGE_CHECK(p::write_text(p::join(src, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"copy\"}\n"));
    JAGE_CHECK(p::write_text(p::join(src, "assets/sub/a.txt"), "alpha\n"));
    const char* left_out[] = {"cache/derived/.hold-123-1.lock", "cache/derived/.holds.lock", "cache/derived/.jage-probe-123-2", "cache/index.json",
                              "builds/out.bin", "assets/scene.json.tmp-123-3", "assets/sub/.hold-77-4.lock"};
    for (const char* rel : left_out) JAGE_CHECK(p::write_text(p::join(src, rel), "x"));
#if !defined(_WIN32)
    // a live lock on Windows cannot be read or stamped by another process; unreadable models it here
    JAGE_CHECK(::chmod(p::join(src, "cache/derived/.hold-123-1.lock").c_str(), 0) == 0);
#endif
    std::string error;
    JAGE_CHECK(t::copy_project(src, dst, error));
    JAGE_CHECK(error.empty());
    std::string text;
    JAGE_CHECK(p::read_text(p::join(dst, "project.json"), text) && text.find("jage-project") != std::string::npos);
    JAGE_CHECK(p::read_text(p::join(dst, "assets/sub/a.txt"), text) && text == "alpha\n");
    for (const char* rel : left_out) JAGE_CHECK(!p::exists(p::join(dst, rel)));
    JAGE_CHECK(!p::exists(p::join(dst, "cache")) && !p::exists(p::join(dst, "builds")));
    JAGE_CHECK(t::project_copy_skips(".hold-8528-1.lock", false) && !t::project_copy_skips("hold.lock", false) && !t::project_copy_skips("cache", false));
#if !defined(_WIN32)
    (void)::chmod(p::join(src, "cache/derived/.hold-123-1.lock").c_str(), 0600);
#endif
    (void)p::remove_directory(dir);
}
