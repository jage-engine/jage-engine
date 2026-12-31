#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::editor {

// The folders a standard Blender install lives in on this platform: /Applications and ~/Applications on macOS,
// Program Files' Blender Foundation on Windows, /opt and /snap/bin on Linux (manual 10, "Blender bridge").
[[nodiscard]] std::vector<std::string> blender_install_roots();

// The Blender blender.open starts: `explicit_path` when given (empty when it does not exist), else JAGE_BLENDER, the PATH,
// then a standard install below one of `install_roots` (the newest version where a root holds several); empty when none is found.
[[nodiscard]] std::string find_blender(std::string_view explicit_path, std::span<const std::string> install_roots);

}  // namespace jage::editor
