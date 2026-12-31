#include "jage/platform/system_font.hpp"

#include <string>

#include "jage/platform/file.hpp"

namespace jage::platform {

bool system_ui_font(SystemFont& out) {
    out = SystemFont{};
    std::string xml;
    if (!read_text("/system/etc/font_fallback.xml", xml) && !read_text("/system/etc/fonts.xml", xml)) return false;
    return parse_android_fonts_xml(xml, "/system/fonts", out);
}

}  // namespace jage::platform
