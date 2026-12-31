// The iOS launch screen asset catalogue (Assets.car): compiles JageSplashBackground from settings.splash through Xcode's actool (manual 28, "iOS").
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ios_internal.hpp"
#include "jage/build/build.hpp"
#include "jage/build/ios.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/splash/splash.hpp"

namespace jage::build::ios {
namespace {

std::string format_component(double v) {
    const double clamped = std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0;
    char buf[32];
    const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), clamped, std::chars_format::fixed, 9);
    if (ec != std::errc{}) return "0.000000000";
    return std::string(buf, end);
}

std::string scratch_directory() {
    static std::atomic<std::uint32_t> seq{0};
    return platform::join(platform::process_temp_directory(), "ios-launch-" + std::to_string(seq.fetch_add(1)));
}

}  // namespace

std::array<double, 3> launch_background_color(const core::json::Value& project_settings, const core::json::Value* profile_settings) {
    splash::SplashSettings settings;
    std::vector<std::string> issues;
    splash::SplashSettings parsed;
    if (splash::settings_from_json(splash::project_splash_json(project_settings, profile_settings), parsed, issues)) settings = std::move(parsed);
    return splash::background_rgb(settings);
}

std::string launch_color_set_json(std::array<double, 3> rgb) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Object components;
    components.emplace_back("alpha", Value("1.000000000"));
    components.emplace_back("blue", Value(format_component(rgb[2])));
    components.emplace_back("green", Value(format_component(rgb[1])));
    components.emplace_back("red", Value(format_component(rgb[0])));
    Object color;
    color.emplace_back("color-space", Value("srgb"));
    color.emplace_back("components", Value(std::move(components)));
    Object entry;
    entry.emplace_back("color", Value(std::move(color)));
    entry.emplace_back("idiom", Value("universal"));
    Object info;
    info.emplace_back("author", Value("xcode"));
    info.emplace_back("version", Value(1));
    Object root;
    root.emplace_back("colors", Value(Array{Value(std::move(entry))}));
    root.emplace_back("info", Value(std::move(info)));
    return core::json::write(Value(std::move(root))) + "\n";
}

bool compile_launch_color_catalog(Variant variant, std::array<double, 3> rgb, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (variant == Variant::Catalyst) {
        error = "a Mac Catalyst bundle uses no iOS launch screen asset catalogue";
        return false;
    }
    if (host_platform() != "macos") {
        error = "compiling the iOS launch screen asset catalogue runs Xcode's actool, which runs on macOS only: build it on a Mac with Xcode";
        return false;
    }
    const std::string work = scratch_directory();
    struct Cleanup {
        std::string dir;
        ~Cleanup() { (void)platform::remove_directory(dir); }
    } cleanup{work};
    const std::string xcassets = platform::join(work, "Launch.xcassets");
    const std::string colorset = platform::join(xcassets, std::string(kLaunchColorName) + ".colorset");
    const std::string compiled = platform::join(work, "out");
    const std::string partial = platform::join(work, "partial.plist");
    if (!platform::create_directories(colorset) || !platform::create_directories(compiled)) {
        error = "cannot create temporary launch screen asset catalogue folder " + work;
        return false;
    }
    if (!platform::write_text(platform::join(xcassets, "Contents.json"), "{\"info\":{\"author\":\"xcode\",\"version\":1}}\n") ||
        !platform::write_text(platform::join(colorset, "Contents.json"), launch_color_set_json(rgb))) {
        error = "cannot write launch screen colour set in " + work;
        return false;
    }
    const std::vector<std::string> args = {
        "actool",
        "--compile",
        detail::safe_path(compiled),
        "--platform",
        std::string(variant_sdk(variant)),
        "--minimum-deployment-target",
        std::string(kMinimumOs),
        "--output-partial-info-plist",
        detail::safe_path(partial),
        detail::safe_path(xcassets),
    };
    detail::ToolRun run;
    if (!detail::run_tool("/usr/bin/xcrun", args, 120, "Xcode's asset catalogue compiler (xcode-select -p)", run, error)) return false;
    if (run.exit_code != 0) {
        error = "xcrun actool failed for the launch screen asset catalogue (exit " + std::to_string(run.exit_code) + "): " + detail::last_line(run.output);
        return false;
    }
    const std::string car = platform::join(compiled, "Assets.car");
    if (!platform::read_file(car, out) || out.empty()) {
        error = "xcrun actool wrote no Assets.car in " + compiled + (run.output.empty() ? std::string() : ": " + detail::last_line(run.output));
        return false;
    }
    return true;
}

}  // namespace jage::build::ios
