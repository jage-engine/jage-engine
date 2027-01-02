#pragma once
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"

namespace jage::build::detail {
[[nodiscard]] int bake_worker();
[[nodiscard]] bool bake_steps(const scene::Project& project, const BuildOptions& options, std::vector<LayoutFile>& files,
                              std::vector<std::string>& notes, std::string& error);
}  // namespace jage::build::detail
