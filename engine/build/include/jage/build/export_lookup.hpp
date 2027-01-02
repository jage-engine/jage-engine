#pragma once
#include <string>
#include <string_view>

#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"

// The lookup jage build makes of installed export packages, in jage::build (manual 28, "Export packages").
namespace jage::build {

struct InstalledExport {
    ExportManifest manifest;
    std::string folder;   // <home>/<engine commit>/<platform>
    std::string runtime;  // its runtime folder
    std::string signing;  // development, release or vendor; listed: no signature, this engine's list names it
};
inline constexpr std::string_view kSigningListed = "listed";
// "release signed", or "named in this engine's list", as a message says who vouches for a package.
[[nodiscard]] inline std::string vouched_by(std::string_view signing) { return signing == kSigningListed ? "named in this engine's list" : std::string(signing) + " signed"; }
// jage build: the runtime of the installed package of `platform`, verified as at its install; `found` false when none is installed.
[[nodiscard]] bool installed_runtime(std::string_view home, std::string_view platform, InstalledExport& out, bool& found, std::string& error);

// The exporter of `platform`: registered, else the plug-in of its installed export package for this host, loaded after the package
// verified; never from another place.
[[nodiscard]] const Exporter* exporter_for(std::string_view platform, std::string& error);

}  // namespace jage::build
