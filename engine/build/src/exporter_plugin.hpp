#pragma once
// The exporter plug-ins loaded from verified export packages (manual 28, "Exporter plug-ins").
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/exporter.hpp"

namespace jage::build::detail {

// Loads the module, checks its interface version and platform, and registers its exporter; the caller verified the module's package.
[[nodiscard]] const Exporter* load_exporter_plugin(const std::string& module, std::string_view platform, std::string& error);
// The findings a plug-in's probe_host answered, at most kMaxPluginFindings: each a plain id other than doctor's own (exporter, csharp, tools)
// and once, its texts through core::finding_text; what does not read is one error `plugin-finding` naming each answer.
inline constexpr std::size_t kMaxPluginFindings = 64;
[[nodiscard]] std::vector<core::Finding> plugin_findings(std::span<const std::string> answers);
// Whether the registered exporter of `platform` came from a plug-in.
[[nodiscard]] bool plugin_exporter(std::string_view platform);

}  // namespace jage::build::detail
