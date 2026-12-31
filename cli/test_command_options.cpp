#include <cstdio>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>

#include "jage/core/command.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::core;
namespace p = jage::platform;

bool accepted(std::string_view command, std::initializer_list<std::string_view> args, p::PathForm form = p::PathForm::Windows) {
    const auto* entry = c::find_command(command);
    JAGE_CHECK(entry != nullptr);
    const auto why = p::detail::check_arguments(entry, args, form, [form](std::string_view path, std::string& error) {
        std::string folded;
        return p::fold_relative(path, folded, error, p::FolderItself::Allowed, form);
    });
    std::printf("    cli.%s: %s\n", std::string(command).c_str(), why.empty() ? "accepted" : why.c_str());
    return why.empty();
}
}  // namespace

JAGE_TEST(command_options, shadow_and_quality_take_the_same_json_setting_on_windows) {
    constexpr std::string_view levels = R"(shadows.level_ends={"metres":[4, 10, 16]})";
    JAGE_CHECK(accepted("shadow", {"levels", "--scenes", "test-scene", "--set", levels, "--at", "6"}));
    JAGE_CHECK(accepted("quality", {"report", "--json", "--set", "shadows.distance=80", "--set", levels}));
}

JAGE_TEST(command_options, text_filters_addresses_and_json_are_values) {
    JAGE_CHECK(accepted("script", {"test", "--filter", R"(^unit\.(one|two):.*$)"}));
    JAGE_CHECK(accepted("report", {"check", "--endpoint", "https://example.test/submit?time=12:45"}));
    JAGE_CHECK(accepted("run", {"record", "--params", R"({"time":"12:45"})"}));
    JAGE_CHECK(accepted("play", {"--project", ".", "--loading-screen", "2:4", "--title", "A: B"}));
    JAGE_CHECK(accepted("report", {"scrub", "--text", "--example: word"}));
    JAGE_CHECK(accepted("build", {"project", "--sign-identity", "Development: example"}));
    JAGE_CHECK(accepted("telemetry", {"scrub", "--text", "../a/b"}, p::PathForm::Posix));
    JAGE_CHECK(accepted("input-overrides", {"set", "--path", "<Keyboard>/g"}));
}

JAGE_TEST(command_options, path_options_keep_their_own_kind_and_undeclared_arguments_stay_checked) {
    JAGE_CHECK(accepted("content", {"release", "--base", "inside/build", "--cache", "inside/cache"}));
    for (const char* path : {"../file", R"(..\file)", "D:/file", R"(D:\file)", "D:file", "//host/share/file", R"(\\host\share\file)"}) {
        JAGE_CHECK(!accepted("content", {"release", "--base", path, "--cache", "inside/cache"}));
        const std::string font = "family=" + std::string(path);
        JAGE_CHECK(!accepted("ui", {"render", "panel", "--font", font}));
    }
    JAGE_CHECK(!accepted("quality", {"report", "--settings", "D:/file"}));
    JAGE_CHECK(!accepted("play", {".", "--load-detail", "coarse", "--record-loads", "D:/file"}));
    JAGE_CHECK(!accepted("shadow", {"levels", "--set", "x=1", "--out", "D:/file"}));
    JAGE_CHECK(!accepted("shadow", {"levels", "--unknown", "key=D:/file"}));
    JAGE_CHECK(!accepted("shadow", {"levels", "--", "--set", "key=D:/file"}));
    JAGE_CHECK(!accepted("shadow", {"levels", "--project", "--set", "D:/file"}));
    JAGE_CHECK(!accepted("build", {"project", "--entitlements", "D:/file"}));
    JAGE_CHECK(!accepted("image", {"compare", "--rule", "D:/file"}));
    JAGE_CHECK(!accepted("run", {"record", "--dataset", "test", "1", "public", "D:/file"}));
}

JAGE_TEST(command_options, building_and_recording_loads_distinguish_switches_values_and_files) {
    const auto* build = c::find_command("build");
    const auto* play = c::find_command("play");
    JAGE_CHECK(build && build->options.kind("--reblock") == c::OptionKind::Flag);
    JAGE_CHECK(play && play->options.kind("--load-detail") == c::OptionKind::Value);
    JAGE_CHECK(play && play->options.kind("--record-loads") == c::OptionKind::Path);
}

JAGE_TEST(command_options, both_update_names_check_feed_folders_and_share_option_kinds) {
    for (const char* command : {"engine", "update"}) {
        const auto* entry = c::find_command(command);
        JAGE_CHECK(entry != nullptr);
        if (!entry) continue;
        for (const char* option : {"--from", "--token-file"}) JAGE_CHECK(entry->options.kind(option) == c::OptionKind::Path);
        for (const char* option : {"--pin", "--keep", "--keep-commit"}) JAGE_CHECK(entry->options.kind(option) == c::OptionKind::Value);
        for (const char* option : {"--json", "--progress"}) JAGE_CHECK(entry->options.kind(option) == c::OptionKind::Flag);
    }
    JAGE_CHECK(accepted("update", {"--from", "feeds/local", "--keep", "2", "--json"}));
    JAGE_CHECK(!accepted("update", {"--from", "D:/feed"}));
    JAGE_CHECK(!accepted("engine", {"update", "--from", "D:/feed"}));
}

JAGE_TEST(command_options, camera_effect_names_and_occlusion_list_counts_are_values) {
    const auto* camera = c::find_command("camera");
    const auto* occlusion = c::find_command("occlusion");
    JAGE_CHECK(camera && camera->options.kind("--on") == c::OptionKind::Value);
    JAGE_CHECK(camera && camera->options.kind("--off") == c::OptionKind::Value);
    JAGE_CHECK(occlusion && occlusion->options.kind("--lists") == c::OptionKind::Value);
}

JAGE_TEST(command_options, option_names_match_the_usage_once) {
    std::size_t commands = 0, options = 0;
    for (const auto& command : c::commands()) {
        const auto& spec = command.options;
        std::set<std::string_view> names;
        for (auto list : {spec.values, spec.paths, spec.flags, spec.group.name}) {
            while (!list.empty()) {
                const auto end = list.find(' ');
                const auto name = list.substr(0, end);
                JAGE_CHECK(!name.empty() && names.insert(name).second);
                if (end == list.npos) break;
                list.remove_prefix(end + 1);
            }
        }
        if (names.empty() && !c::modules().empty()) continue;  // A module can register a command without option kinds.
        std::set<std::string_view> usage;
        auto text = command.usage;
        while (text.find("--") != text.npos) {
            text.remove_prefix(text.find("--") + 2);
            const auto name = text.substr(0, text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-"));
            if (!name.empty()) usage.insert(name);
        }
        for (const auto name : usage)
            if (!names.contains(name)) std::printf("    %s: missing option kind for --%s\n", std::string(command.name).c_str(), std::string(name).c_str());
        for (const auto name : names)
            if (!usage.contains(name)) std::printf("    %s: --%s is absent from the usage\n", std::string(command.name).c_str(), std::string(name).c_str());
        JAGE_CHECK(usage == names);
        if (!names.empty()) ++commands;
        options += names.size();
    }
    std::printf("    %zu commands with %zu option declarations\n", commands, options);
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
