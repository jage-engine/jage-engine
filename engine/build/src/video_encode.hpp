#pragma once
#include "jage/platform/file.hpp"
#include <string>
#include <string_view>

namespace jage::build {
bool encode_movie(std::string_view target, std::string& source, jage::platform::ScopedTempDir& folder, std::size_t index, std::string& error);
}
