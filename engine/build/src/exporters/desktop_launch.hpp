#pragma once
#include <string>
#include <string_view>

#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/json.hpp"

namespace jage::build::detail {

inline constexpr ExporterOption kDesktopLaunchOptions[] = {
    {"launch", "", true},
    {"launch-timeout", "seconds", true, core::OptionKind::Value},
};

// Validates --launch, --launch-timeout and trailing arguments after -- before a desktop build starts.
[[nodiscard]] bool desktop_check_launch_options(const BuildOptions& options, std::string_view platform, std::string& error);

// True when a desktop build requested --launch.
[[nodiscard]] bool desktop_launches(const BuildOptions& options) noexcept;

// Runs the built desktop executable with live output streaming and an optional time limit.
[[nodiscard]] bool desktop_launch(std::string_view platform, std::string_view display_name, const BuildOptions& options,
                                  const BuildResult& result, bool json, core::json::Object& report, int& exit_code, std::string& error);

}  // namespace jage::build::detail
