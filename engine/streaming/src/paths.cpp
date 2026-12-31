#include "jage/streaming/paths.hpp"

#include "jage/platform/file.hpp"

namespace jage::streaming {

bool streaming_cache_path(const scene::Project& project, std::string_view world, std::string_view relative, std::string& path, std::string& error) {
    path.clear();
    std::string folded;
    error.clear();
    if (world.empty() || world.find('/') != std::string_view::npos || !platform::fold_relative(world, folded, error) || folded != world) {
        error = "the world name " + platform::detail::quoted(world) + " is not one folder name" + (error.empty() ? std::string() : ": " + error);
        return false;
    }
    return project.cache_file("streaming/" + std::string(world) + (relative.empty() ? std::string() : "/" + std::string(relative)), path, error);
}

bool default_index_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error) { return streaming_cache_path(project, world, "world.jageworld", path, error); }

std::string default_index_path(const scene::Project& project, std::string_view world) {
    std::string path, error;
    return default_index_path(project, world, path, error) ? path : std::string();
}

}  // namespace jage::streaming
