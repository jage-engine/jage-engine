#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace jage::assets {

void begin_load_recording();
[[nodiscard]] bool recording_loads() noexcept;
// Successful named lookups give the path relative to the assets folder.
void record_load(std::string_view path);
[[nodiscard]] std::vector<std::string> end_load_recording();

}  // namespace jage::assets
