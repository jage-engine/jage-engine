#include "jage/platform/system_font.hpp"

#include <string>

#include "jage/platform/library.hpp"

namespace jage::platform {
namespace {

// fontconfig's C API as far as a match needs it, loaded at run time: a system without fontconfig uses the shipped faces.
struct Fontconfig {
    using Init = void* (*)();
    using NameParse = void* (*)(const unsigned char*);
    using Substitute = int (*)(void*, void*, int);
    using DefaultSubstitute = void (*)(void*);
    using Match = void* (*)(void*, void*, int*);
    using GetString = int (*)(const void*, const char*, int, unsigned char**);
    using GetInteger = int (*)(const void*, const char*, int, int*);
    using Destroy = void (*)(void*);
    Library library;
    Init init = nullptr;
    NameParse parse = nullptr;
    Substitute substitute = nullptr;
    DefaultSubstitute defaults = nullptr;
    Match match = nullptr;
    GetString get_string = nullptr;
    GetInteger get_integer = nullptr;
    Destroy destroy_pattern = nullptr, destroy_config = nullptr;

    bool load() {
        std::string error;
        if (!library.open("libfontconfig.so.1", error)) return false;
        init = reinterpret_cast<Init>(library.symbol("FcInitLoadConfigAndFonts"));
        parse = reinterpret_cast<NameParse>(library.symbol("FcNameParse"));
        substitute = reinterpret_cast<Substitute>(library.symbol("FcConfigSubstitute"));
        defaults = reinterpret_cast<DefaultSubstitute>(library.symbol("FcDefaultSubstitute"));
        match = reinterpret_cast<Match>(library.symbol("FcFontMatch"));
        get_string = reinterpret_cast<GetString>(library.symbol("FcPatternGetString"));
        get_integer = reinterpret_cast<GetInteger>(library.symbol("FcPatternGetInteger"));
        destroy_pattern = reinterpret_cast<Destroy>(library.symbol("FcPatternDestroy"));
        destroy_config = reinterpret_cast<Destroy>(library.symbol("FcConfigDestroy"));
        return init != nullptr && parse != nullptr && substitute != nullptr && defaults != nullptr && match != nullptr && get_string != nullptr && get_integer != nullptr &&
               destroy_pattern != nullptr && destroy_config != nullptr;
    }

    // The file of the best match of a pattern, empty for none or for a face inside a collection.
    bool file_of(void* config, const char* name, std::string& file, std::string& family) const {
        void* pattern = parse(reinterpret_cast<const unsigned char*>(name));
        if (pattern == nullptr) return false;
        constexpr int kMatchPattern = 0;
        (void)substitute(config, pattern, kMatchPattern);
        defaults(pattern);
        int result = 0;
        void* found = match(config, pattern, &result);
        destroy_pattern(pattern);
        if (found == nullptr) return false;
        unsigned char* path = nullptr;
        unsigned char* fam = nullptr;
        int index = 0;
        const bool ok = get_string(found, "file", 0, &path) == 0 && path != nullptr && (get_integer(found, "index", 0, &index) != 0 || index == 0);
        if (ok) file = reinterpret_cast<const char*>(path);
        if (get_string(found, "family", 0, &fam) == 0 && fam != nullptr) family = reinterpret_cast<const char*>(fam);
        destroy_pattern(found);
        return ok;
    }
};

// Loaded once and never unloaded: fontconfig's own caches stay reachable through its globals until the process ends.
const Fontconfig* fontconfig() {
    static const Fontconfig* const loaded = [] {
        auto* fc = new Fontconfig;
        if (fc->load()) return static_cast<const Fontconfig*>(fc);
        delete fc;
        return static_cast<const Fontconfig*>(nullptr);
    }();
    return loaded;
}

}  // namespace

bool system_ui_font(SystemFont& out) {
    out = SystemFont{};
    const Fontconfig* const loaded = fontconfig();
    if (loaded == nullptr) return false;
    const Fontconfig& fc = *loaded;
    void* config = fc.init();
    if (config == nullptr) return false;
    std::string family;
    bool ok = fc.file_of(config, "sans-serif", out.regular, out.family);
    std::string bold;
    if (ok && fc.file_of(config, "sans-serif:weight=200", bold, family) && bold != out.regular) out.bold = bold;
    fc.destroy_config(config);
    if (!ok) out = SystemFont{};
    return ok;
}

}  // namespace jage::platform
