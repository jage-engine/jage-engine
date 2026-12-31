#pragma once
// What the builder's side of export packages shares (manual 28, "Export packages"): the checks against this engine's exporters.
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/export_lookup.hpp"

namespace jage::build::detail {

// an export package installs into this engine: bound to it or in its range, an exporter of the engine or a plug-in of this interface version, this host
[[nodiscard]] bool export_installs_here(const ExportManifest& m, std::string& error);
// an installed package's signed manifest, checked as at its install; with `files` every file against it
[[nodiscard]] bool check_installed(const std::string& folder, std::string_view home, InstalledExport& out, std::vector<std::string>& mismatches, bool files, std::string& error);

}  // namespace jage::build::detail
