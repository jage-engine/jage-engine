#include <string>
#include <string_view>

#include "notices.hpp"
#include "jage/build/build.hpp"
#include "jage/core/third_party.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;

JAGE_TEST(notices, dotnet_labels_match_the_first_lines_of_their_own_text) {
    const std::string rule = "\n" + std::string(80, '=') + "\n";
    const std::string_view text = jage::core::third_party_notices();
    bool sdk = false;
    for (const std::string_view name : jage::core::third_party_names()) {
        if (!name.starts_with(".NET ") && !name.starts_with("Mono runtime for the browser")) continue;
        const auto start = text.find(rule + std::string(name) + " ");
        JAGE_CHECK(start != std::string_view::npos);
        if (start == std::string_view::npos) return;
        const auto end = text.find(rule, start + rule.size());
        JAGE_CHECK(end != std::string_view::npos);
        if (end == std::string_view::npos) return;
        const auto header = text.substr(start + rule.size(), end - start - rule.size());
        const auto body = text.substr(end + rule.size());
        if (name == ".NET runtime") sdk = true;
        if (name == ".NET runtime" && b::host_platform() == "windows") {
            JAGE_CHECK(header.contains("\nLicence: MICROSOFT .NET LIBRARY\n"));
            JAGE_CHECK(body.starts_with("\nMICROSOFT SOFTWARE LICENSE TERMS\nMICROSOFT .NET LIBRARY"));
            JAGE_CHECK(header.contains("dotnet/host/fxr/") && header.contains("dotnet/shared/Microsoft.NETCore.App/") && header.contains("coreclr.dll"));
        } else {
            JAGE_CHECK(header.contains("\nLicence: MIT\n"));
            JAGE_CHECK(body.starts_with("\nThe MIT License (MIT)\n"));
        }
    }
    JAGE_CHECK(sdk);
}

JAGE_TEST(notices, target_notices_select_only_packed_features_in_name_order) {
    const jage::test::TempDir dir_tmp_1("target-notices", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string file = p::join(dir, "runtime-notices.json");
    JAGE_CHECK(p::write_text(file, R"({"version":1,"platform":"android","entries":[
        {"name":"Vulkan-Headers","feature":"","text":"Vulkan licence\n"},
        {"name":"JAGE Engine","feature":"","text":"JAGE licence\n"},
        {"name":"ARCore","feature":"arcore","text":"ARCore licence\n"},
        {"name":"Vulkan-ValidationLayers","feature":"validation","text":"Layer licence\n"},
        {"name":".NET NativeAOT","feature":"csharp","text":"NativeAOT licence\n"},
        {"name":"Android NDK","feature":"","file":"","text":"NDK licence\n"},
        {"name":"Noto Sans Thai","feature":"","file":"fonts/OFL-NotoSansThai.txt","text":"Thai licence\n"}]})"));
    const std::string heading = "Third-party software in JAGE and in the games built with it\n\nJAGE licence\n";  // the engine first, then by name
    std::string text, error;
    bool thai = false;
    const auto holds = [&](std::string_view f) { return thai && f == "fonts/OFL-NotoSansThai.txt"; };
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {}, holds, text, error));
    JAGE_CHECK(text == heading + "NDK licence\nVulkan licence\n");
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {"csharp"}, holds, text, error));
    JAGE_CHECK(text == heading + "NativeAOT licence\nNDK licence\nVulkan licence\n");
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {"arcore"}, holds, text, error));
    JAGE_CHECK(text == heading + "NDK licence\nARCore licence\nVulkan licence\n");
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {"csharp", "arcore"}, holds, text, error));
    JAGE_CHECK(text == heading + "NativeAOT licence\nNDK licence\nARCore licence\nVulkan licence\n");
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {"validation"}, holds, text, error));
    JAGE_CHECK(text == heading + "NDK licence\nVulkan licence\nLayer licence\n");
    thai = true;  // a build that ships the Thai font names it, no other one does
    JAGE_CHECK(b::detail::game_notices(dir, "android", false, {}, holds, text, error));
    JAGE_CHECK(text == heading + "NDK licence\nThai licence\nVulkan licence\n");
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(!b::detail::game_notices(dir, "android", false, {}, holds, text, error));
    JAGE_CHECK(text.empty() && error.find("runtime-notices.json") != std::string::npos);
    JAGE_CHECK(p::write_text(file, R"({"version":1,"platform":"windows","entries":[]})"));
    JAGE_CHECK(!b::detail::game_notices(dir, "android", false, {"csharp", "arcore"}, holds, text, error));
    JAGE_CHECK(p::write_text(file, R"({"version":1,"platform":"android","entries":[{"name":"NDK","feature":"","text":"licence"}]})"));
    JAGE_CHECK(!b::detail::game_notices(dir, "android", false, {"csharp"}, holds, text, error) && error.find("selected feature") != std::string::npos);
    (void)p::remove_directory(dir);
}
