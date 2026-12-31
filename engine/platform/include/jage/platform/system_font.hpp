#pragma once
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// The operating system's UI font as files the engine reads (manual 13, "Default fonts").
struct SystemFont {
    std::string family;           // "SF Pro", "Segoe UI", "Roboto"
    std::string regular;          // the file of the regular face
    std::string bold;             // the file of a separate bold face; empty when the platform keeps bold in the regular file (a variable font)
    float regular_weight = 0;     // variable wght coordinate for regular when the platform names one (0: font default)
    float bold_weight = 0;        // variable wght coordinate for bold inside the regular file (0: none)
    bool optical_size = false;    // match the opsz axis to the drawn point size (Apple SF)
    bool apply_tracking = false;  // apply the font's trak table at the drawn point size (Apple SF)
};

// The platform's UI font: CoreText on macOS and iOS, the message font on Windows, fontconfig's sans-serif on Linux, fonts.xml on Android.
// False on a platform without one: text of the family "system" draws with the shipped faces.
[[nodiscard]] bool system_ui_font(SystemFont& out);

// Parses Android's fonts.xml or font_fallback.xml for the sans-serif regular and bold faces (separate file or variable wght axis).
[[nodiscard]] bool parse_android_fonts_xml(std::string_view xml, std::string_view font_dir, SystemFont& out,
                                           bool (*file_exists)(std::string_view) = nullptr);

}  // namespace jage::platform

JAGE_FP_STRICT_END
