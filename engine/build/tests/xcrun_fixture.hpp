#pragma once
// The stand-in Xcode in a developer folder of the test's own: macOS's xcrun, xcodebuild and xcode-select shims run <DEVELOPER_DIR>/usr/bin/xcrun, so every call reaches it.
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "package_fixture.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace xcrun_fixture {

namespace p = jage::platform;

struct StandinXcrun {
    StandinXcrun(const jage::test::TempDir& tmp, const std::string& devices, const std::string& scenario = {})
        : developer(tmp.child("Xcode.app/Contents/Developer")), calls(tmp.child("xcrun-calls.txt")), env_developer("DEVELOPER_DIR", developer), env_fixtures("JAGE_STANDIN_XCRUN_FIXTURES", JAGE_XCODE_FIXTURES),
          env_devices("JAGE_STANDIN_XCRUN_DEVICES", devices), env_calls("JAGE_STANDIN_XCRUN_CALLS", calls), env_scenario("JAGE_STANDIN_XCRUN_SCENARIO", scenario) {
        const std::string xcrun = p::join(developer, "usr/bin/xcrun");
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(JAGE_STANDIN_XCRUN, bytes) && p::create_directories(p::parent_path(xcrun)) && p::write_file(xcrun, bytes) && p::set_executable(xcrun) &&
                   p::write_text(p::join(developer, "usr/bin/devicectl"), "stand-in\n"));
    }
    // each call as "<pid> <arguments>"
    std::vector<std::string> call_lines() const {
        std::string text;
        std::vector<std::string> out;
        if (!p::read_text(calls, text)) return out;
        for (std::size_t at = 0, nl = 0; (nl = text.find('\n', at)) != std::string::npos; at = nl + 1) out.push_back(text.substr(at, nl - at));
        return out;
    }
    std::vector<std::uint32_t> pids() const {
        std::vector<std::uint32_t> out;
        for (const std::string& l : call_lines()) out.push_back(static_cast<std::uint32_t>(std::strtoul(l.c_str(), nullptr, 10)));
        return out;
    }
    bool called(std::string_view words) const {
        for (const std::string& l : call_lines()) if (l.find(words) != std::string::npos) return true;
        return false;
    }
    std::string developer, calls;
    package_fixture::EnvVar env_developer, env_fixtures, env_devices, env_calls, env_scenario;
};

}  // namespace xcrun_fixture
