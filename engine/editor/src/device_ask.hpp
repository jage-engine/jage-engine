#pragma once
#include <string>
#include <string_view>

namespace jage::editor {

// True when a build of this person went to the device before, or when they say yes now, for which `id` is its serial or UDID; without a window the answer is no.
[[nodiscard]] bool person_takes_device(std::string_view platform, const std::string& id, const std::string& name);
[[nodiscard]] bool ask_for_device(std::string_view platform, const std::string& id, const std::string& name);  // the question itself, for one no build went to

}  // namespace jage::editor
