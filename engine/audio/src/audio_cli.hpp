#pragma once
#include "jage/audio/audio.hpp"

namespace jage::audio::command_detail {

std::string arg(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {});
double num(std::span<const std::string_view> args, std::string_view name, double fallback);
assets::AudioClip tone(double hz, double seconds, std::uint32_t rate, float amplitude, bool click = false);
void print(const core::json::Value& v);
bool start(std::span<const std::string_view> args, std::string_view fallback_device);
bool check(bool ok, const char* what);

}  // namespace jage::audio::command_detail
