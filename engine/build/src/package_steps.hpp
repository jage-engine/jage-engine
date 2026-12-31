#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"

namespace jage::scene { class Project; }
namespace jage::assets { struct GamePackage; }

namespace jage::build {
[[nodiscard]] bool package_steps_allowed(const core::json::Value* steps, std::string_view package, std::string& error);
[[nodiscard]] bool run_package_steps(std::span<const assets::GamePackage> closure, const scene::Project& project, const BuildOptions& options,
                                     std::string_view product, std::string_view executable, std::vector<LayoutFile>& files,
                                     std::vector<PackageBuildStep>& report, std::string& error, std::string_view layout = {}, const ExportJob* job = nullptr,
                                     std::vector<std::string>* notes = nullptr);
}
