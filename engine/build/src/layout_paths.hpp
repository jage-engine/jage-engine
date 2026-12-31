#pragma once
// The paths a build's manifest lists: inside the build, or one parent step from a layout form's folder to its code.
#include <string>
#include <string_view>

#include "jage/build/exporter.hpp"
#include "jage/platform/file.hpp"

namespace jage::build::detail {

// a file the manifest names inside its build: it folds below the build folder (fold_relative), after the one parent step to a layout form's code (a bundle's, an APK's)
inline bool inside_build(std::string_view path) {
    for (const LayoutForm& f : layout_forms())
        if (path.starts_with(f.code_step)) { path.remove_prefix(f.code_step.size()); break; }
    std::string folded, error;
    return platform::fold_relative(path, folded, error);
}

// the parent step of a listed file leads from a layout form's folder to its code (a bundle's Resources to its MacOS, an APK's assets to its lib)
inline bool parent_step_allowed(std::string_view layout, std::string_view path) {
    for (const LayoutForm& f : layout_forms())
        if (path.starts_with(f.code_step)) return f.step_allowed(layout);
    return !path.starts_with("../");
}

}  // namespace jage::build::detail
