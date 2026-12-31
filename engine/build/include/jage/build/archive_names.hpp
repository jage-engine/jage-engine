#pragma once
#include <string>
#include <string_view>

// The names an archive, an installed folder and a feed carry (manual 28, "Feeds").
namespace jage::build {

struct ArchiveNames {
    std::string_view manifest, signature;  // at the root of an archive and of the folder it installs
    std::string_view format;               // the manifest's tag, of every kind
    std::string_view export_ending, package_ending;
    std::string_view export_feed, package_feed;  // the tags of index.json and packages.json

    [[nodiscard]] constexpr bool meta(std::string_view path) const { return path == manifest || path == signature; }
};

inline constexpr ArchiveNames kArchiveNames{"jage-export.json", "jage-export.sig", "jage-export-package", ".jageexport", ".jagepackage", "jage-export-feed", "jage-package-feed"};
}  // namespace jage::build
