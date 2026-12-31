#include "jage/platform/system_font.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>

#include <climits>
#include <cstdint>

namespace jage::platform {
namespace {

std::string string_of(CFStringRef s) {
    if (s == nullptr) return {};
    const CFIndex length = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<std::size_t>(length), '\0');
    if (!CFStringGetCString(s, out.data(), length, kCFStringEncodingUTF8)) return {};
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

// The file, family and optional wght variation coordinate of a UI font type; false when CoreText names no file.
bool ui_font_file(CTFontUIFontType type, std::string& file, std::string& family, float& wght) {
    wght = 0.0f;
    CTFontRef font = CTFontCreateUIFontForLanguage(type, 0, nullptr);
    if (font == nullptr) return false;
    bool ok = false;
    if (CFURLRef url = static_cast<CFURLRef>(CTFontCopyAttribute(font, kCTFontURLAttribute))) {
        char path[PATH_MAX];
        if (CFURLGetFileSystemRepresentation(url, true, reinterpret_cast<UInt8*>(path), sizeof path)) { file = path; ok = true; }
        CFRelease(url);
    }
    if (CFStringRef name = CTFontCopyFamilyName(font)) { family = string_of(name); CFRelease(name); }
    if (CFDictionaryRef variation = CTFontCopyVariation(font)) {
        const std::int32_t wght_tag = 0x77676874;  // 'wght'
        if (CFNumberRef key = CFNumberCreate(nullptr, kCFNumberSInt32Type, &wght_tag)) {
            if (const void* raw = CFDictionaryGetValue(variation, key)) {
                double val = 0.0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(raw), kCFNumberDoubleType, &val) && val > 0.0) wght = static_cast<float>(val);
            }
            CFRelease(key);
        }
        CFRelease(variation);
    }
    CFRelease(font);
    return ok;
}

}  // namespace

bool system_ui_font(SystemFont& out) {
    out = SystemFont{};
    std::string family;
    float regular_wght = 0.0f;
    if (!ui_font_file(kCTFontUIFontSystem, out.regular, out.family, regular_wght)) { out = SystemFont{}; return false; }
    out.optical_size = true;
    out.apply_tracking = true;
    out.regular_weight = regular_wght;
    std::string bold;
    float bold_wght = 0.0f;
    if (ui_font_file(kCTFontUIFontEmphasizedSystem, bold, family, bold_wght)) {
        if (bold != out.regular) out.bold = bold;
        else out.bold_weight = bold_wght > 0.0f ? bold_wght : 700.0f;
    }
    return true;
}

}  // namespace jage::platform
