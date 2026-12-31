#include "x11_api.hpp"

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

const Api& api() {
    static const Api* const a = [] {
        auto* made = new Api();  // never unloaded: Xlib's own exit handlers and a Vulkan driver hold it
        load(*made);
        return made;
    }();
    return *a;
}

}  // namespace jage::platform::x11
