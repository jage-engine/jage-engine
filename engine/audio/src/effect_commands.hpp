#pragma once
// `jage audio ir`, the effect benchmark (effect_commands.cpp).
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/audio/audio.hpp"

namespace jage::audio {

int cmd_ir(std::span<const std::string_view> args);
int cmd_effect_bench(std::span<const std::string_view> args);
bool probe_effects();
bool probe_convolution();

}  // namespace jage::audio
