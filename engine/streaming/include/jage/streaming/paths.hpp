#pragma once
#include <string>
#include <string_view>

#include "jage/scene/project.hpp"

namespace jage::streaming {

// <cache>/streaming/<world>/<relative> below the cache root, one folder name per world (manual 11, "Paths of a project").
[[nodiscard]] bool streaming_cache_path(const scene::Project& project, std::string_view world, std::string_view relative, std::string& path, std::string& error);
// <cache>/streaming/<world>/world.jageworld (its state: ".state" appended); the string form is empty on a refusal.
[[nodiscard]] bool default_index_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error);
[[nodiscard]] std::string default_index_path(const scene::Project& project, std::string_view world);

}  // namespace jage::streaming
