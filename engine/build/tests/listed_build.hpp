// The authoring step a test project's commit holds before a build: its sources listed in the manifest (manual 10, "Listing").
#pragma once
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/build/build.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace jage::build::testing {

// every source below assets/ listed, as jage assets scan lists them
inline void list_sources(const std::string& project) {
    assets::Database db(project);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
}
// a build or a layout of a project whose sources the commit lists; a folder that is no project is left as it is
inline bool listed_build(const BuildOptions& o, BuildResult& r, std::string& error) {
    if (platform::exists(platform::join(o.project, "project.json"))) list_sources(o.project);
    return build_project(o, r, error);
}
inline bool listed_collect(const std::string& project, std::vector<PackItem>& items, std::vector<std::string>& warnings, std::string& error) {
    if (platform::exists(platform::join(project, "project.json"))) list_sources(project);
    return collect_items(project, items, warnings, error);
}

}  // namespace jage::build::testing
