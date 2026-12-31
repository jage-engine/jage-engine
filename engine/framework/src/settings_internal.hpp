#pragma once
#include "jage/framework/settings.hpp"

namespace jage::framework::settings_detail {
bool parse(const SettingDesc& desc, std::string_view text, SettingValue& out, std::string& error);
bool valid(const SettingDesc& desc, const SettingValue& value, std::string& error);
bool control(std::string_view device, std::string_view path);
std::optional<std::string> binding(const SettingDesc& desc);
bool store_binding(const Setting& setting);
}  // namespace jage::framework::settings_detail
