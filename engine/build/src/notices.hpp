#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::build::detail {

bool road_notices(const std::string& project, std::string& notices, std::string& error);
void keep_road_notices(const std::vector<std::uint8_t>& before, std::string& notices);

// A file of the layout, or a runtime folder (trailing slash) containing at least one runtime file.
using LayoutHolds = std::function<bool(std::string_view path)>;
// The notices of a game: the host's entries on the host's platform where the exporter takes them (`host_notices`), else the runtime
// catalogue's, those of each selected feature (csharp, and the exporter's: arcore) and of each file in the layout.
[[nodiscard]] bool game_notices(const std::string& runtime, std::string_view platform, bool host_notices, const std::vector<std::string>& features,
                                const LayoutHolds& holds, std::string& notices, std::string& error);
// The same merged across every ABI's runtime catalogue (identical entries deduplicated, conflicting texts refused).
[[nodiscard]] bool game_notices(std::span<const std::string> runtimes, std::string_view platform, bool host_notices, const std::vector<std::string>& features,
                                const LayoutHolds& holds, std::string& notices, std::string& error);

}  // namespace jage::build::detail
