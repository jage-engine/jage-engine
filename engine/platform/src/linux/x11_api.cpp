#include "x11_api.hpp"

#include <cstdlib>

namespace jage::platform::x11 {
namespace {

template <typename Fn>
bool bind(const Library& library, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(library.symbol(name));
    return out != nullptr;
}

void load(Api& a) {
    std::string why;
    if (!a.x11.open("libX11.so.6", why)) {
        a.error = "libX11 cannot be loaded (" + why + ")";
        return;
    }
    const char* missing = nullptr;
#define JAGE_X11_BIND(result, name, parameters) if (!bind(a.x11, #name, a.name)) missing = #name;
    JAGE_X11_FUNCTIONS(JAGE_X11_BIND)
    JAGE_X11_DRAW_FUNCTIONS(JAGE_X11_BIND)
#undef JAGE_X11_BIND
    if (missing != nullptr) {
        a.error = std::string("libX11 lacks ") + missing;
        return;
    }
    (void)bind(a.x11, "XSetIOErrorExitHandler", a.XSetIOErrorExitHandler);
    (void)a.XInitThreads();  // before any other call: a Vulkan driver uses the connection from the render thread
    (void)a.XSetErrorHandler([](XDisplay*, XErrorEvent*) { return 0; });  // Xlib's own ends the process; the window system sets its own
    a.has_input = a.xi.open("libXi.so.6", why);
#define JAGE_X11_BIND(result, name, parameters) a.has_input = a.has_input && bind(a.xi, #name, a.name);
    JAGE_X11_INPUT_FUNCTIONS(JAGE_X11_BIND)
#undef JAGE_X11_BIND
    a.has_randr = a.xrandr.open("libXrandr.so.2", why);
#define JAGE_X11_BIND(result, name, parameters) a.has_randr = a.has_randr && bind(a.xrandr, #name, a.name);
    JAGE_X11_RANDR_FUNCTIONS(JAGE_X11_BIND)
#undef JAGE_X11_BIND
}

}  // namespace

float scale_of(std::string_view resources) {
    constexpr std::string_view kName = "Xft.dpi:";
    for (std::size_t at = resources.find(kName); at != std::string_view::npos; at = resources.find(kName, at + 1)) {
        if (at != 0 && resources[at - 1] != '\n') continue;
        const std::string value(resources.substr(at + kName.size(), 24));
        const long dpi = std::strtol(value.c_str(), nullptr, 10);
        return dpi >= 48 && dpi <= 960 ? static_cast<float>(dpi) / 96.0f : 1.0f;
    }
    return 1.0f;
}

const Api& api() {
    static const Api* const a = [] {
        auto* made = new Api();  // never unloaded: Xlib's own exit handlers and a Vulkan driver hold it
        load(*made);
        return made;
    }();
    return *a;
}

}  // namespace jage::platform::x11
