// Linux X11 cursor shape helper over runtime-loaded libX11 and optional libXcursor (no X11 build headers).
#include "cursor_x11.hpp"

#include <array>
#include <mutex>
#include <string>
#include <unordered_map>

#include "jage/platform/library.hpp"
#include "x11_cursor_translate.hpp"

namespace jage::platform::x11 {
namespace {

using XWindow = unsigned long;
using XCursor = unsigned long;

using CreateFontCursorFn = XCursor (*)(void*, unsigned int);
using DefineCursorFn = int (*)(void*, XWindow, XCursor);
using FreeCursorFn = int (*)(void*, XCursor);
using FlushFn = int (*)(void*);
using XcursorLoadFn = XCursor (*)(void*, const char*);

struct XCursorApi {
    Library x11;
    Library xcursor;
    CreateFontCursorFn create_font_cursor = nullptr;
    DefineCursorFn define_cursor = nullptr;
    FreeCursorFn free_cursor = nullptr;
    FlushFn flush = nullptr;
    XcursorLoadFn load_themed = nullptr;
    bool ready = false;
};

template <typename Fn>
bool bind_sym(const Library& lib, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(lib.symbol(name));
    return out != nullptr;
}

XCursorApi& api() {
    static XCursorApi a = [] {
        XCursorApi r;
        std::string err;
        if (!r.x11.open("libX11.so.6", err)) return r;
        r.ready = bind_sym(r.x11, "XCreateFontCursor", r.create_font_cursor) &&
                  bind_sym(r.x11, "XDefineCursor", r.define_cursor) &&
                  bind_sym(r.x11, "XFreeCursor", r.free_cursor) &&
                  bind_sym(r.x11, "XFlush", r.flush);
        if (r.ready && r.xcursor.open("libXcursor.so.1", err)) (void)bind_sym(r.xcursor, "XcursorLibraryLoadCursor", r.load_themed);
        return r;
    }();
    return a;
}

constexpr std::size_t kShapes = static_cast<std::size_t>(CursorShape::Count);
struct DisplayCache {
    std::array<XCursor, kShapes> cursors{};
};

std::mutex& cache_mutex() { static std::mutex m; return m; }
std::unordered_map<void*, DisplayCache>& cache_map() { static std::unordered_map<void*, DisplayCache> m; return m; }

XCursor resolve_cursor(XCursorApi& a, void* display, CursorShape shape) noexcept {
    const std::size_t idx = static_cast<std::size_t>(shape) < kShapes ? static_cast<std::size_t>(shape) : 0u;
    const std::lock_guard lock(cache_mutex());
    DisplayCache& dc = cache_map()[display];
    if (dc.cursors[idx] != 0) return dc.cursors[idx];
    const CursorMapping m = cursor_mapping(shape);
    XCursor c = 0;
    if (a.load_themed != nullptr) {
        c = a.load_themed(display, m.theme_name.data());
        if (c == 0) c = a.load_themed(display, m.fallback_name.data());
    }
    if (c == 0) c = a.create_font_cursor(display, static_cast<unsigned int>(m.glyph));
    dc.cursors[idx] = c;
    return c;
}

}  // namespace

bool apply_cursor_shape(void* display, std::uintptr_t window, CursorShape shape) noexcept {
    if (display == nullptr || window == 0) return false;
    XCursorApi& a = api();
    if (!a.ready) return false;
    const XCursor c = resolve_cursor(a, display, shape);
    if (c == 0) return false;
    (void)a.define_cursor(display, static_cast<XWindow>(window), c);
    (void)a.flush(display);
    return true;
}

void forget_display_cursors(void* display) noexcept {
    if (display == nullptr) return;
    XCursorApi& a = api();
    DisplayCache gone;
    {
        const std::lock_guard lock(cache_mutex());
        const auto it = cache_map().find(display);
        if (it == cache_map().end()) return;
        gone = it->second;
        cache_map().erase(it);
    }
    if (!a.ready) return;
    for (const XCursor c : gone.cursors) if (c != 0) (void)a.free_cursor(display, c);
}

}  // namespace jage::platform::x11
