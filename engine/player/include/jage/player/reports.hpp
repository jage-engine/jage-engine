#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::telemetry {

[[nodiscard]] std::string scrub(std::string_view text);

// Versions the engine itself knows: a word of a log that is one of them says nothing about a person.
struct KnownVersions {
    std::string_view engine;  // core::version_string()
    std::string_view system;  // platform::os_version(), also its number part alone
    std::string_view game;    // the project's text: counts only as three numbers with or without a tag
};
[[nodiscard]] std::string scrub(std::string_view text, const KnownVersions& known);
[[nodiscard]] bool valid_endpoint(std::string_view url);

// Call at each player start with the game's current choice and whenever that choice changes.
[[nodiscard]] bool configure_reports(std::string_view endpoint, bool self_hosted_eu, bool consent);
struct BugReport {
    std::string_view category, text, scene;
    std::array<float, 3> position{};
    std::span<const std::uint8_t> rgba{};
    std::uint32_t width = 0, height = 0;
    bool confirmed = false;
};
// A receipt means the report is durable locally. A refusal returns an empty string.
[[nodiscard]] std::string submit(const BugReport& report);
[[nodiscard]] std::uint32_t pending_reports();

}  // namespace jage::telemetry
JAGE_FP_STRICT_END
