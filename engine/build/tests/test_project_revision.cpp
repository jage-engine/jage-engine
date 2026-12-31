// The project's commit of a development build and the git that is asked for it.
#include <algorithm>
#include <string>
#include <vector>

#include "project_revision.hpp"
#include "jage/build/build.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "xcrun_fixture.hpp"

namespace {

namespace b = jage::build;
namespace p = jage::platform;

const std::string kCommit(40, 'a');

// how often macOS's /usr/bin/git ran: it hands its call to the stand-in xcrun of the developer folder
std::size_t system_gits(const xcrun_fixture::StandinXcrun& xcode) {
    const std::vector<std::string> calls = xcode.call_lines();
    return static_cast<std::size_t>(std::count_if(calls.begin(), calls.end(), [](const std::string& l) { return l.find(" git -C ") != std::string::npos; }));
}

// a git of the user's own, which names one commit
void write_git(const std::string& file) {
    JAGE_CHECK(p::create_directories(p::parent_path(file)) && p::write_text(file, "#!/bin/sh\nset -eu\ncase \"$*\" in *rev-parse*) echo " + kCommit + ";; esac\nexit 0\n") && p::set_executable(file));
}

}  // namespace

JAGE_TEST(development, a_mac_without_developer_tools_is_not_asked_for_its_git) {
    if (b::host_platform() != "macos") return;  // only a Mac has a git that opens a window
    const jage::test::TempDir tmp("project-revision");
    const std::string project = tmp.child("project"), own = tmp.child("own/git");
    JAGE_CHECK(p::create_directories(project));
    const xcrun_fixture::StandinXcrun xcode(tmp, "standin-devicectl-devices.json");
    const package_fixture::EnvVar system_path("PATH", "/usr/bin:/bin");
    JAGE_CHECK(b::detail::project_revision(project).commit == "unknown" && system_gits(xcode) == 0);
    // the user's own git answers without the tools, wherever the system's stands behind it
    write_git(own);
    {
        const package_fixture::EnvVar own_path("PATH", std::string(p::parent_path(own)) + ":/usr/bin:/bin");
        const b::detail::ProjectRevision r = b::detail::project_revision(project);
        JAGE_CHECK(r.commit == kCommit && r.dirty == false && system_gits(xcode) == 0);
    }
    // with the tools the system's git is asked
    write_git(p::join(xcode.developer, "usr/bin/git"));
    (void)b::detail::project_revision(project);
    JAGE_CHECK(system_gits(xcode) > 0);
}
