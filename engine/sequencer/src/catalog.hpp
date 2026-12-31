#pragma once
#include <span>
#include <string_view>

namespace jage::sequencer {
int catalog_command(std::span<const std::string_view> args);
}
