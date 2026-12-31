#include "terms_window.hpp"

#include "jage/platform/process.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace jage::editor {

bool system_speaks_german() {
#if defined(_WIN32)
    return PRIMARYLANGID(::GetUserDefaultUILanguage()) == LANG_GERMAN;
#else
    std::string language;
    return platform::get_env("LANG", language) && language.starts_with("de");
#endif
}

}  // namespace jage::editor
