// Win32 backend of window.hpp: WndProc event translation, pointer-message touch, XInput gamepads, joysticks, the clipboard.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <windows.h>
#include <imm.h>
#include <windowsx.h>
#include <xinput.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "../common/xinput_translate.hpp"
#include "win32_hid_gamepad.hpp"
#include "win32_hid_internal.hpp"
#include "win32_joysticks.hpp"
#include "win32_pointer_translate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/display_rate.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

struct WindowRecord {
    HWND hwnd = nullptr;
    bool captured = false;
    bool recentre = false;  // the centre moves are read against is new: the next one is a place to start from
    POINT free_at{};  // screen position the capture took the cursor from
    bool confined = false;  // the cursor is clipped to the client area
    CursorShape cursor_shape = CursorShape::Arrow;
    std::uint32_t width = 0, height = 0;
    float scale = 1.0f;
    bool high_dpi = true;  // false: a DPI-unaware window, one pixel per point at any scaling
    bool minimized = false;
    HBRUSH background = nullptr;  // WM_ERASEBKGND fill: what the window shows before the first present; the swapchain covers it from then on
    WindowMode mode = WindowMode::Windowed;
    LONG_PTR framed_style = 0;  // the style and placement a full-screen mode leaves, to come back to
    WINDOWPLACEMENT framed{};
    HMONITOR timed_monitor = nullptr;
    std::int64_t refresh_ns = 0;
    bool display_switched = false;  // an exclusive mode changed the display's mode
    bool activated = false;  // its first show asked for the foreground
    HIMC saved_imc = nullptr;  // IME context disassociated while a password field holds focus
    bool ime_disabled = false;
    bool system_menu_keys = true;  // WindowDesc::system_menu_keys
    backend::Utf16TextDecoder text_decoder{};  // combines UTF-16 surrogate pairs arriving across two WM_CHAR messages
    HWND parent = nullptr;  // a hosted window's host (WindowDesc::host): the window is its child and fills its client area
    bool host_gone = false;  // WindowClose was sent for a host that went away
};

static_assert(static_cast<std::uint32_t>(PT_TOUCH) == win32::kPointerTouch && static_cast<std::uint32_t>(PT_PEN) == win32::kPointerPen);
static_assert(static_cast<std::uint32_t>(POINTER_FLAG_INRANGE) == win32::kPointerFlagInRange && static_cast<std::uint32_t>(POINTER_FLAG_INCONTACT) == win32::kPointerFlagInContact && static_cast<std::uint32_t>(POINTER_FLAG_CANCELED) == win32::kPointerFlagCanceled);
static_assert(static_cast<std::uint32_t>(TOUCH_MASK_CONTACTAREA) == win32::kTouchMaskContactArea && static_cast<std::uint32_t>(TOUCH_MASK_PRESSURE) == win32::kTouchMaskPressure);
static_assert(static_cast<std::uint32_t>(PEN_FLAG_BARREL) == win32::kPenFlagBarrel && static_cast<std::uint32_t>(PEN_FLAG_INVERTED) == win32::kPenFlagInverted && static_cast<std::uint32_t>(PEN_FLAG_ERASER) == win32::kPenFlagEraser);
static_assert(static_cast<std::uint32_t>(PEN_MASK_PRESSURE) == win32::kPenMaskPressure && static_cast<std::uint32_t>(PEN_MASK_TILT_X) == win32::kPenMaskTiltX && static_cast<std::uint32_t>(PEN_MASK_TILT_Y) == win32::kPenMaskTiltY && static_cast<std::uint32_t>(PEN_MASK_ROTATION) == win32::kPenMaskTurn);

std::unordered_map<WindowId, WindowRecord*> g_windows;
std::unordered_map<HWND, WindowId> g_by_hwnd;
win32::PointerTranslator g_pointer_translator;
std::vector<Event> g_pointer_scratch;
struct PenSource { HANDLE device = nullptr; std::uint32_t tablet = 0; };
PenSource g_pen_source;

// The tablet behind a pointer's device, asked for anew when its pen comes into range: a handle may name another device after a plug.
std::uint32_t pen_source(HANDLE device, bool enters) {
    if (!enters && device == g_pen_source.device) return g_pen_source.tablet;
    g_pen_source = {device, 0};
    if (device == nullptr) return 0;
    RID_DEVICE_INFO raw{};
    raw.cbSize = sizeof raw;
    UINT size = sizeof raw;
    std::string key, name;
    if (::GetRawInputDeviceInfoW(device, RIDI_DEVICEINFO, &raw, &size) != static_cast<UINT>(-1) && raw.dwType == RIM_TYPEHID)
        key = usb_key(static_cast<std::uint32_t>(raw.hid.dwVendorId), static_cast<std::uint32_t>(raw.hid.dwProductId));
    POINTER_DEVICE_INFO shown{};
    if (::GetPointerDevice(device, &shown) && shown.productString[0] != 0) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, shown.productString, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) { name.resize(static_cast<std::size_t>(n - 1)); ::WideCharToMultiByte(CP_UTF8, 0, shown.productString, -1, name.data(), n, nullptr, nullptr); }
    }
    g_pen_source.tablet = pen_tablet(key.empty() ? name : key, name);
    return g_pen_source.tablet;
}
std::vector<POINTER_TOUCH_INFO> g_touch_history_heap;
std::vector<POINTER_PEN_INFO> g_pen_history_heap;
std::vector<win32::TouchPacket> g_touch_packets_heap;
std::vector<win32::PenPacket> g_pen_packets_heap;
WindowId g_next_id = 1;
int g_cursor_hide_count = 0;

HCURSOR win32_cursor(CursorShape shape) noexcept {
    LPCWSTR res = MAKEINTRESOURCEW(32512);  // IDC_ARROW
    switch (shape) {
        case CursorShape::Arrow: res = MAKEINTRESOURCEW(32512); break;             // IDC_ARROW
        case CursorShape::Text: res = MAKEINTRESOURCEW(32513); break;              // IDC_IBEAM
        case CursorShape::Hand: res = MAKEINTRESOURCEW(32649); break;              // IDC_HAND
        case CursorShape::ResizeHorizontal: res = MAKEINTRESOURCEW(32644); break;  // IDC_SIZEWE
        case CursorShape::ResizeVertical: res = MAKEINTRESOURCEW(32645); break;    // IDC_SIZENS
        case CursorShape::ResizeDiagNWSE: res = MAKEINTRESOURCEW(32642); break;    // IDC_SIZENWSE
        case CursorShape::ResizeDiagNESW: res = MAKEINTRESOURCEW(32643); break;    // IDC_SIZENESW
        case CursorShape::Move: res = MAKEINTRESOURCEW(32646); break;              // IDC_SIZEALL
        case CursorShape::NotAllowed: res = MAKEINTRESOURCEW(32648); break;        // IDC_NO
        case CursorShape::Crosshair: res = MAKEINTRESOURCEW(32515); break;         // IDC_CROSS
        case CursorShape::Pen: res = MAKEINTRESOURCEW(32631); break;               // the pen of the system's cursor set, without an IDC name
        case CursorShape::Pin: res = MAKEINTRESOURCEW(32671); break;               // IDC_PIN
        case CursorShape::Count: break;
    }
    const HCURSOR made = ::LoadCursorW(nullptr, res);
    return made != nullptr || (shape != CursorShape::Pen && shape != CursorShape::Pin) ? made : ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32515));
}
bool g_initialised = false, g_has_display = false;
std::atomic<bool> g_running{false};  // from init() to shutdown(): the window system and the pads are polled
DWORD g_main_thread = 0;  // the thread init ran on: wake_events posts to its queue
constexpr UINT kRunOnEventThread = WM_APP + 0x51;

// A call another thread hands to the event thread: taken once it runs there, abandoned when the caller stopped waiting.
struct EventThreadCall {
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> fn;
    bool taken = false, done = false, abandoned = false;
};

void run_posted_call(LPARAM param) {
    const std::unique_ptr<std::shared_ptr<EventThreadCall>> held(reinterpret_cast<std::shared_ptr<EventThreadCall>*>(param));
    EventThreadCall& call = **held;
    {
        const std::lock_guard lock(call.mutex);
        if (call.abandoned) return;
        call.taken = true;
    }
    call.changed.notify_all();
    call.fn();
    {
        const std::lock_guard lock(call.mutex);
        call.done = true;
    }
    call.changed.notify_all();
}
const wchar_t* const kClass = L"JageWindow";

void push(const Event& e) { backend::queue_event(e); }

Key translate_key(WPARAM vk, LPARAM lp) {
    const bool ext = (lp & (1 << 24)) != 0;
    switch (vk) {
        case VK_SHIFT: return ::MapVirtualKeyW(static_cast<UINT>((lp >> 16) & 0xFF), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? Key::RightShift : Key::LeftShift;
        case VK_CONTROL: return ext ? Key::RightControl : Key::LeftControl;
        case VK_MENU: return ext ? Key::RightAlt : Key::LeftAlt;
        case VK_LWIN: return Key::LeftSuper; case VK_RWIN: return Key::RightSuper; case VK_APPS: return Key::Menu;
        case VK_SPACE: return Key::Space; case VK_OEM_7: return Key::Apostrophe; case VK_OEM_COMMA: return Key::Comma; case VK_OEM_MINUS: return Key::Minus;
        case VK_OEM_PERIOD: return Key::Period; case VK_OEM_2: return Key::Slash; case VK_OEM_1: return Key::Semicolon; case VK_OEM_PLUS: return Key::Equal;
        case VK_OEM_4: return Key::LeftBracket; case VK_OEM_5: return Key::Backslash; case VK_OEM_6: return Key::RightBracket; case VK_OEM_3: return Key::GraveAccent;
        case VK_ESCAPE: return Key::Escape; case VK_RETURN: return ext ? Key::KpEnter : Key::Enter; case VK_TAB: return Key::Tab; case VK_BACK: return Key::Backspace;
        case VK_INSERT: return Key::Insert; case VK_DELETE: return Key::Delete; case VK_RIGHT: return Key::Right; case VK_LEFT: return Key::Left; case VK_DOWN: return Key::Down; case VK_UP: return Key::Up;
        case VK_PRIOR: return Key::PageUp; case VK_NEXT: return Key::PageDown; case VK_HOME: return Key::Home; case VK_END: return Key::End; case VK_CAPITAL: return Key::CapsLock;
        case VK_SCROLL: return Key::ScrollLock; case VK_NUMLOCK: return Key::NumLock; case VK_SNAPSHOT: return Key::PrintScreen; case VK_PAUSE: return Key::Pause;
        case VK_DECIMAL: return Key::KpDecimal; case VK_DIVIDE: return Key::KpDivide; case VK_MULTIPLY: return Key::KpMultiply; case VK_SUBTRACT: return Key::KpSubtract; case VK_ADD: return Key::KpAdd;
        default: break;
    }
    if (vk >= '0' && vk <= '9') return static_cast<Key>(static_cast<int>(Key::D0) + static_cast<int>(vk - '0'));
    if (vk >= 'A' && vk <= 'Z') return static_cast<Key>(static_cast<int>(Key::A) + static_cast<int>(vk - 'A'));
    if (vk >= VK_F1 && vk <= VK_F20) return static_cast<Key>(static_cast<int>(Key::F1) + static_cast<int>(vk - VK_F1));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return static_cast<Key>(static_cast<int>(Key::Kp0) + static_cast<int>(vk - VK_NUMPAD0));
    return Key::Unknown;
}

// The printing keys by scan code (set 1): the key's place, which no layout moves.
constexpr std::array<Key, 0x36> kScanPlaces = {
    Key::Unknown, Key::Unknown, Key::D1, Key::D2, Key::D3, Key::D4, Key::D5, Key::D6, Key::D7, Key::D8, Key::D9, Key::D0, Key::Minus, Key::Equal, Key::Unknown, Key::Unknown,
    Key::Q, Key::W, Key::E, Key::R, Key::T, Key::Y, Key::U, Key::I, Key::O, Key::P, Key::LeftBracket, Key::RightBracket, Key::Unknown, Key::Unknown, Key::A, Key::S,
    Key::D, Key::F, Key::G, Key::H, Key::J, Key::K, Key::L, Key::Semicolon, Key::Apostrophe, Key::GraveAccent, Key::Unknown, Key::Backslash, Key::Z, Key::X, Key::C, Key::V,
    Key::B, Key::N, Key::M, Key::Comma, Key::Period, Key::Slash};

// A message that carries no scan code names its key alone; one an input method or a text injection took names none.
Key place_key(WPARAM vk, LPARAM lp) {
    if (vk == VK_PROCESSKEY || vk == VK_PACKET) return Key::Unknown;
    const auto scan = static_cast<std::size_t>((lp >> 16) & 0xFF);
    if ((lp & (1 << 24)) == 0 && scan < kScanPlaces.size() && kScanPlaces[scan] != Key::Unknown) return kScanPlaces[scan];
    return translate_key(vk, lp);
}

// The virtual key the current layout gives a printing key's place, 0 for a key that prints nothing.
UINT virtual_key_at(Key place) {
    for (std::size_t scan = 0; scan < kScanPlaces.size(); ++scan)
        if (place != Key::Unknown && kScanPlaces[scan] == place) return ::MapVirtualKeyW(static_cast<UINT>(scan), MAPVK_VSC_TO_VK);
    return 0;
}

Modifiers current_mods() {
    Modifiers m;
    m.shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    m.control = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    m.alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    m.super = ((::GetKeyState(VK_LWIN) | ::GetKeyState(VK_RWIN)) & 0x8000) != 0;
    return m;
}

// The keyboard now, not the thread's message state: the probe of the input core (manual 04, "Focus loss").
Modifiers modifiers_now() {
    Modifiers m;
    m.shift = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    m.control = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    m.alt = (::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    m.super = ((::GetAsyncKeyState(VK_LWIN) | ::GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
    return m;
}
bool key_held_now(Key k) {
    static const auto vks = [] {
        std::array<int, static_cast<std::size_t>(Key::Count)> table{};
        for (int vk = 255; vk >= 1; --vk)
            if (const Key key = translate_key(static_cast<WPARAM>(vk), 0); key != Key::Unknown) table[static_cast<std::size_t>(key)] = vk;
        return table;
    }();
    const UINT printing = virtual_key_at(k);
    const int vk = printing != 0 ? static_cast<int>(printing) : vks[static_cast<std::size_t>(k)];
    return vk == 0 || (::GetAsyncKeyState(vk) & 0x8000) != 0;  // a key no virtual key names alone (the keypad's Enter): the system does not say
}

WindowRecord* record(WindowId id) { auto it = g_windows.find(id); return it == g_windows.end() ? nullptr : it->second; }
// The cursor's clip follows the client area of a window that holds it, after a move or a resize too.
void clip_cursor(WindowRecord* r) {
    if (r == nullptr || !(r->captured || r->confined)) return;
    r->recentre = r->captured;
    RECT rc;
    ::GetClientRect(r->hwnd, &rc);
    ::MapWindowPoints(r->hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    ::ClipCursor(&rc);
}
float scale_of(WindowId id) { const WindowRecord* r = record(id); return r != nullptr && r->scale > 0.0f ? r->scale : 1.0f; }

void mouse_button(HWND hwnd, EventType type, MouseButton b, LPARAM lp) {
    if (win32::is_pen_or_touch_extra_info(static_cast<std::uintptr_t>(::GetMessageExtraInfo()))) return;
    const WindowId id = g_by_hwnd[hwnd];
    Event e; e.type = type; e.window = id; e.button = b; e.pointer_kind = PointerKind::Mouse;
    e.pressure = type == EventType::MouseDown ? 1.0f : 0.0f;
    e.x = static_cast<float>(GET_X_LPARAM(lp)) / scale_of(id); e.y = static_cast<float>(GET_Y_LPARAM(lp)) / scale_of(id); e.mods = current_mods();
    if (type == EventType::MouseDown) ::SetCapture(hwnd); else ::ReleaseCapture();
    push(e);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const auto it = g_by_hwnd.find(hwnd);
    const WindowId id = it == g_by_hwnd.end() ? 0 : it->second;
    switch (msg) {
        case WM_ERASEBKGND: {
            WindowRecord* r = record(id);
            if (r == nullptr || r->background == nullptr) break;
            RECT rc; ::GetClientRect(hwnd, &rc);
            ::FillRect(reinterpret_cast<HDC>(wp), &rc, r->background);
            return 1;
        }
        case WM_CLOSE: { Event e; e.type = EventType::WindowClose; e.window = id; push(e); return 0; }
        case WM_DESTROY: {
            // a host that is destroyed takes its children with it: the hosted window is gone, its game ends as at a close
            WindowRecord* r = record(id);
            if (r == nullptr || r->parent == nullptr) break;
            g_by_hwnd.erase(hwnd);
            r->hwnd = nullptr;
            if (!r->host_gone) { r->host_gone = true; Event e; e.type = EventType::WindowClose; e.window = id; push(e); }
            return 0;
        }
        case WM_QUERYENDSESSION: return TRUE;  // answered at once and never refused: the save waits for WM_ENDSESSION
        case WM_ENDSESSION: {
            if (wp == 0) return 0;
            // the session may end as soon as this returns: the game saves here, under a block reason that lives only that long
            (void)::ShutdownBlockReasonCreate(hwnd, L"Saving the game");
            announce_session_end();
            end_crash_run();  // nothing after this return is certain to run
            finish_logs();
            (void)::ShutdownBlockReasonDestroy(hwnd);
            return 0;
        }
        case WM_SIZE: {
            WindowRecord* r = record(id);
            if (r == nullptr) break;
            // a minimised window reports 0 x 0: the size stays, the minimise and the restore are events of their own
            if (wp == SIZE_MINIMIZED) { r->minimized = true; Event e; e.type = EventType::WindowMinimize; e.window = id; push(e); return 0; }
            if (r->minimized) { r->minimized = false; Event e; e.type = EventType::WindowRestore; e.window = id; push(e); }
            r->width = LOWORD(lp); r->height = HIWORD(lp);
            Event e; e.type = EventType::WindowResize; e.window = id; e.width = r->width; e.height = r->height; e.dpi_scale = r->scale; push(e);
            clip_cursor(r);
            return 0;
        }
        case WM_DISPLAYCHANGE:
            if (WindowRecord* r = record(id)) r->timed_monitor = nullptr;
            break;
        case WM_DPICHANGED: {
            WindowRecord* r = record(id);
            if (r != nullptr && !r->high_dpi) return 0;
            if (r != nullptr) r->scale = static_cast<float>(HIWORD(wp)) / 96.0f;
            const RECT* rc = reinterpret_cast<const RECT*>(lp);
            ::SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
            Event e; e.type = EventType::WindowDpiChanged; e.window = id; e.dpi_scale = r ? r->scale : 1.0f; push(e);
            return 0;
        }
        case WM_SETFOCUS: { Event e; e.type = EventType::WindowFocus; e.window = id; push(e); return 0; }
        case WM_KILLFOCUS: {
            if (WindowRecord* r = record(id); r != nullptr) r->text_decoder.reset();
            g_pointer_translator.blur();
            backend::window_deactivated(id);
            Event e; e.type = EventType::WindowBlur; e.window = id; e.pen_stays = true; push(e);
            return 0;
        }
        case WM_MOVE: {
            Event e; e.type = EventType::WindowMoved; e.window = id;
            RECT wr{};
            if (::GetWindowRect(hwnd, &wr)) { e.x = static_cast<float>(wr.left); e.y = static_cast<float>(wr.top); }
            push(e); clip_cursor(record(id)); return 0;
        }
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
            const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            Event e; e.type = down ? EventType::KeyDown : EventType::KeyUp; e.window = id; e.key = place_key(wp, lp); e.printed = printed_key(e.key); e.repeat = down && (lp & (1 << 30)) != 0; e.mods = current_mods();
            push(e);
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;  // Alt+F4 closes through WM_CLOSE
            return 0;
        }
        case WM_CHAR: {
            if (WindowRecord* r = record(id); r != nullptr) backend::handle_win32_char(id, r->text_decoder, static_cast<std::uintptr_t>(wp));
            return 0;
        }
        case WM_SYSCHAR: {
            // a child's Alt+Space goes to its host, whose menu would hold this thread too
            const WindowRecord* r = record(id);
            if (r != nullptr && r->parent != nullptr && !r->system_menu_keys) return 0;
            break;
        }
        case WM_SYSCOMMAND: {
            // the system menu by a key; a click on the title bar's icon is SC_MOUSEMENU
            const WindowRecord* r = record(id);
            if (r != nullptr && !r->system_menu_keys && (wp & 0xFFF0) == SC_KEYMENU) return 0;
            break;
        }
        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT) {
                if (const WindowRecord* r = record(id); r != nullptr) {
                    bool vis = true;
                    const CursorMode mode = cursor_mode(id, &vis);
                    if (r->captured || mode == CursorMode::Locked || !vis || g_cursor_hide_count > 0) ::SetCursor(nullptr);
                    else ::SetCursor(win32_cursor(r->cursor_shape));
                    return TRUE;
                }
            }
            break;
        }
        case WM_MOUSEMOVE: {
            if (win32::is_pen_or_touch_extra_info(static_cast<std::uintptr_t>(::GetMessageExtraInfo()))) return 0;
            WindowRecord* r = record(id);
            Event e; e.type = EventType::MouseMove; e.window = id; e.pointer_kind = PointerKind::Mouse;
            e.pressure = (wp & MK_LBUTTON) != 0 ? 1.0f : 0.0f;
            e.mods = current_mods();
            if (r != nullptr && r->captured) {
                RECT rc; ::GetClientRect(hwnd, &rc);
                POINT c{(rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2};
                e.x = static_cast<float>(GET_X_LPARAM(lp) - c.x) / r->scale; e.y = static_cast<float>(GET_Y_LPARAM(lp) - c.y) / r->scale;
                const bool starts = std::exchange(r->recentre, false);
                if (e.x != 0 || e.y != 0) { ::ClientToScreen(hwnd, &c); ::SetCursorPos(c.x, c.y); if (!starts) push(e); }
            } else {
                e.x = static_cast<float>(GET_X_LPARAM(lp)) / scale_of(id); e.y = static_cast<float>(GET_Y_LPARAM(lp)) / scale_of(id); push(e);
            }
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd, 0}; ::TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE: { Event e; e.type = EventType::MouseLeave; e.window = id; e.pointer_kind = PointerKind::Mouse; e.pressure = 0.0f; push(e); return 0; }
        case WM_LBUTTONDOWN: mouse_button(hwnd, EventType::MouseDown, MouseButton::Left, lp); return 0;
        case WM_LBUTTONUP: mouse_button(hwnd, EventType::MouseUp, MouseButton::Left, lp); return 0;
        case WM_RBUTTONDOWN: mouse_button(hwnd, EventType::MouseDown, MouseButton::Right, lp); return 0;
        case WM_RBUTTONUP: mouse_button(hwnd, EventType::MouseUp, MouseButton::Right, lp); return 0;
        case WM_MBUTTONDOWN: mouse_button(hwnd, EventType::MouseDown, MouseButton::Middle, lp); return 0;
        case WM_MBUTTONUP: mouse_button(hwnd, EventType::MouseUp, MouseButton::Middle, lp); return 0;
        case WM_XBUTTONDOWN: mouse_button(hwnd, EventType::MouseDown, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? MouseButton::Button4 : MouseButton::Button5, lp); return 0;
        case WM_XBUTTONUP: mouse_button(hwnd, EventType::MouseUp, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? MouseButton::Button4 : MouseButton::Button5, lp); return 0;
        case WM_MOUSEWHEEL: { Event e; e.type = EventType::MouseScroll; e.window = id; e.pointer_kind = PointerKind::Mouse; e.pressure = 0.0f; e.y = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA; e.mods = current_mods(); push(e); return 0; }
        case WM_MOUSEHWHEEL: { Event e; e.type = EventType::MouseScroll; e.window = id; e.pointer_kind = PointerKind::Mouse; e.pressure = 0.0f; e.x = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA; e.mods = current_mods(); push(e); return 0; }
        case WM_POINTERENTER: case WM_POINTERDOWN: case WM_POINTERUPDATE: case WM_POINTERUP: case WM_POINTERLEAVE: case WM_POINTERCAPTURECHANGED: {
            const UINT32 pointer = GET_POINTERID_WPARAM(wp);
            const auto lose = [&] {
                g_pointer_scratch.clear();
                if (!g_pointer_translator.capture_changed(pointer, id, g_pointer_scratch)) return false;
                for (const Event& e : g_pointer_scratch) push(e);
                return true;
            };
            if (msg == WM_POINTERCAPTURECHANGED) { if (!lose()) break; return 0; }
            const bool over = msg == WM_POINTERUP || msg == WM_POINTERLEAVE;  // of a device that went, the system may say no more than this
            POINTER_INPUT_TYPE type = PT_POINTER;
            if (!::GetPointerType(pointer, &type)) { if (!over || !lose()) break; return 0; }
            if (type != PT_TOUCH && type != PT_PEN) break;
            const win32::PointerMessage pmsg = msg == WM_POINTERENTER ? win32::PointerMessage::Enter
                : msg == WM_POINTERDOWN ? win32::PointerMessage::Down
                : msg == WM_POINTERUP ? win32::PointerMessage::Up
                : msg == WM_POINTERLEAVE ? win32::PointerMessage::Leave : win32::PointerMessage::Update;
            const Modifiers mods = current_mods();
            const float scale = scale_of(id);
            g_pointer_scratch.clear();
            constexpr UINT32 kStackHistory = 64u;
            if (type == PT_TOUCH) {
                POINTER_TOUCH_INFO info{};
                if (!::GetPointerTouchInfo(pointer, &info)) return 0;
                UINT32 count = std::max<UINT32>(1u, info.pointerInfo.historyCount);
                POINTER_TOUCH_INFO stack_hist[kStackHistory];
                POINTER_TOUCH_INFO* hist = stack_hist;
                if (count > 1u) {
                    if (count > kStackHistory) { g_touch_history_heap.resize(count); hist = g_touch_history_heap.data(); }
                    if (!::GetPointerTouchInfoHistory(pointer, &count, hist) || count == 0u) { hist[0] = info; count = 1u; }
                } else {
                    hist[0] = info;
                }
                win32::TouchPacket stack_pkts[kStackHistory];
                win32::TouchPacket* pkts = stack_pkts;
                if (count > kStackHistory) { g_touch_packets_heap.resize(count); pkts = g_touch_packets_heap.data(); }
                for (UINT32 k = 0; k < count; ++k) {
                    const POINTER_TOUCH_INFO& h = hist[count - 1u - k];
                    POINT at = h.pointerInfo.ptPixelLocation;
                    ::ScreenToClient(hwnd, &at);
                    pkts[k] = win32::TouchPacket{pointer, static_cast<float>(at.x), static_cast<float>(at.y), h.touchMask, h.pressure,
                                                 static_cast<std::int32_t>(h.rcContact.left), static_cast<std::int32_t>(h.rcContact.top),
                                                 static_cast<std::int32_t>(h.rcContact.right), static_cast<std::int32_t>(h.rcContact.bottom), mods};
                }
                g_pointer_translator.translate_touch(pmsg, std::span<const win32::TouchPacket>(pkts, count), scale, id, g_pointer_scratch);
            } else {
                POINTER_PEN_INFO info{};
                if (!::GetPointerPenInfo(pointer, &info)) { if (over) (void)lose(); return 0; }
                const std::uint32_t tablet = pen_source(info.pointerInfo.sourceDevice, msg == WM_POINTERENTER);
                UINT32 count = std::max<UINT32>(1u, info.pointerInfo.historyCount);
                POINTER_PEN_INFO stack_hist[kStackHistory];
                POINTER_PEN_INFO* hist = stack_hist;
                if (count > 1u) {
                    if (count > kStackHistory) { g_pen_history_heap.resize(count); hist = g_pen_history_heap.data(); }
                    if (!::GetPointerPenInfoHistory(pointer, &count, hist) || count == 0u) { hist[0] = info; count = 1u; }
                } else {
                    hist[0] = info;
                }
                win32::PenPacket stack_pkts[kStackHistory];
                win32::PenPacket* pkts = stack_pkts;
                if (count > kStackHistory) { g_pen_packets_heap.resize(count); pkts = g_pen_packets_heap.data(); }
                for (UINT32 k = 0; k < count; ++k) {
                    const POINTER_PEN_INFO& h = hist[count - 1u - k];
                    POINT at = h.pointerInfo.ptPixelLocation;
                    ::ScreenToClient(hwnd, &at);
                    pkts[k] = win32::PenPacket{pointer, static_cast<float>(at.x), static_cast<float>(at.y), h.pointerInfo.pointerFlags,
                                               h.penFlags, h.penMask, h.pressure, h.tiltX, h.tiltY, mods, h.rotation, tablet};
                }
                g_pointer_translator.translate_pen(pmsg, std::span<const win32::PenPacket>(pkts, count), scale, id, g_pointer_scratch);
            }
            for (const Event& e : g_pointer_scratch) push(e);
            return 0;
        }
        case WM_INPUTLANGCHANGE: { backend::note_keyboard_layout_changed(); break; }
        case WM_DEVICECHANGE: { win32_joysticks_changed(); Event e; e.type = EventType::GamepadConnected; push(e); break; }
        default: break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

// The icon resource of jage.exe (icon/jage.rc) and of a built game's program (its build writes it); other executables carry none and get null.
constexpr WORD kAppIconResource = 1;
HICON load_app_icon(int width, int height) {
    return static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kAppIconResource), IMAGE_ICON, width, height, LR_DEFAULTCOLOR | LR_SHARED));
}

bool register_window_class() {
    static const bool registered = [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
        wc.lpfnWndProc = &wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.hIcon = load_app_icon(::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON));         // Alt+Tab and the taskbar
        wc.hIconSm = load_app_icon(::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON));  // the title bar
        wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW, wide in every character-set build
        wc.lpszClassName = kClass;
        return ::RegisterClassExW(&wc) != 0;
    }();
    return registered;
}

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

void native_wait(double timeout_seconds) { (void)::MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(timeout_seconds * 1000.0), QS_ALLINPUT, MWMO_INPUTAVAILABLE); }
void native_wake() noexcept { if (g_main_thread != 0) (void)::PostThreadMessageW(g_main_thread, WM_NULL, 0, 0); }

}  // namespace

bool backend::win32_run_on_event_thread(const std::function<void()>& fn, unsigned wait_ms) {
    if (!g_running || g_main_thread == 0 || g_main_thread == ::GetCurrentThreadId()) return false;
    auto call = std::make_shared<EventThreadCall>();
    call->fn = fn;
    auto* held = new std::shared_ptr<EventThreadCall>(call);
    if (::PostThreadMessageW(g_main_thread, kRunOnEventThread, 0, reinterpret_cast<LPARAM>(held)) == 0) { delete held; return false; }
    std::unique_lock lock(call->mutex);
    if (!call->changed.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return call->taken; })) { call->abandoned = true; return false; }
    call->changed.wait(lock, [&] { return call->done; });
    return true;
}

bool init() {
    if (g_initialised) {
        g_running = g_has_display;
        if (g_running) { backend::set_native_wait(&native_wait, &native_wake); (void)backend::set_keyboard_probe({&modifiers_now, &key_held_now}); }
        return g_has_display;
    }
    g_main_thread = ::GetCurrentThreadId();
    g_initialised = true;
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // a service or SSH session has no visible window station: windows open there, but nothing presents (CreateSwapChainForHwnd fails)
    USEROBJECTFLAGS station{};
    HWINSTA ws = ::GetProcessWindowStation();
    const bool visible = ws != nullptr && ::GetUserObjectInformationW(ws, UOI_FLAGS, &station, sizeof station, nullptr) && (station.dwFlags & WSF_VISIBLE) != 0;
    g_has_display = visible && register_window_class() && ::GetSystemMetrics(SM_CXSCREEN) > 0;
    if (g_has_display) backend::set_native_wait(&native_wait, &native_wake);
    g_running = g_has_display;
    if (g_running) (void)backend::set_keyboard_probe({&modifiers_now, &key_held_now});
    return g_has_display;
}

void shutdown() noexcept {
    backend::release_all_secure_input();
    for (auto& [id, r] : g_windows) { r->host_gone = true; if (r->hwnd != nullptr) ::DestroyWindow(r->hwnd); delete r; }
    g_windows.clear();
    g_by_hwnd.clear();
    if (!g_running) return;
    g_running = false;
    backend::set_native_wait(nullptr, nullptr);
    (void)backend::set_keyboard_probe({});
    win32_shutdown_hid_gamepads();
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) backend::set_gamepad(i, GamepadState{});  // nothing polls the pads until the next init()
    win32_rest_joysticks();
}

bool has_display() noexcept { return g_has_display; }

bool apply_app_icon() { return load_app_icon(::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON)) != nullptr; }
std::size_t app_icon_representations() noexcept { return apply_app_icon() ? 1 : 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }  // a Windows game has no menu bar
AppIdentity app_identity() { return {}; }

// A child window over the host's whole client area, the host's DPI its own (manual 04, "Hosted windows").
static WindowId create_hosted_window(const WindowDesc& desc) {
    HWND parent = static_cast<HWND>(desc.host);
    if (::IsWindow(parent) == 0) { core::emit(core::Severity::Error, "platform", "the host handle names no window"); return 0; }
    RECT client{};
    (void)::GetClientRect(parent, &client);
    auto* r = new WindowRecord();
    r->parent = parent;
    r->high_dpi = desc.high_dpi;
    const DWORD style = static_cast<DWORD>(WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | (desc.visible ? WS_VISIBLE : 0L));
    r->hwnd = ::CreateWindowExW(0, kClass, wide(desc.title).c_str(), style, 0, 0, client.right, client.bottom, parent, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (r->hwnd == nullptr) { delete r; core::emit(core::Severity::Error, "platform", "the system did not make a window in the host"); return 0; }
    const UINT dpi = desc.high_dpi ? ::GetDpiForWindow(r->hwnd) : 96u;
    r->scale = static_cast<float>(dpi != 0 ? dpi : 96u) / 96.0f;
    r->activated = true;  // a hosted window never asks for the foreground
    const WindowId id = g_next_id++;
    g_windows[id] = r;
    g_by_hwnd[r->hwnd] = id;
    set_window_background(id, desc.background[0], desc.background[1], desc.background[2]);
    r->width = static_cast<std::uint32_t>(client.right);
    r->height = static_cast<std::uint32_t>(client.bottom);
    return id;
}

// A topmost popup over the virtual screen: every display, the taskbar under it.
static WindowId create_cover_window(const WindowDesc& desc) {
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN), y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int w = ::GetSystemMetrics(SM_CXVIRTUALSCREEN), h = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    auto* r = new WindowRecord();
    r->high_dpi = true;
    r->hwnd = ::CreateWindowExW(WS_EX_TOPMOST, kClass, wide(desc.title).c_str(), WS_POPUP, x, y, w, h, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (r->hwnd == nullptr) { delete r; return 0; }
    const UINT dpi = ::GetDpiForWindow(r->hwnd);
    r->scale = static_cast<float>(dpi != 0 ? dpi : 96u) / 96.0f;
    r->mode = WindowMode::FullScreenWindow;
    const WindowId id = g_next_id++;
    g_windows[id] = r;
    g_by_hwnd[r->hwnd] = id;
    set_window_background(id, desc.background[0], desc.background[1], desc.background[2]);
    RECT client{};
    ::GetClientRect(r->hwnd, &client);
    r->width = static_cast<std::uint32_t>(client.right);
    r->height = static_cast<std::uint32_t>(client.bottom);
    if (desc.visible) { r->activated = true; ::ShowWindow(r->hwnd, SW_SHOW); (void)::SetForegroundWindow(r->hwnd); }
    return id;
}

// The host's client area is followed at every poll; a host that is gone closes the window.
static void follow_hosts() {
    for (const auto& [id, r] : g_windows) {
        if (r->parent == nullptr || r->host_gone) continue;
        if (r->hwnd == nullptr || ::IsWindow(r->parent) == 0) {
            r->host_gone = true;
            Event e; e.type = EventType::WindowClose; e.window = id; push(e);
            continue;
        }
        RECT client{};
        if (::GetClientRect(r->parent, &client) == 0) continue;
        if (static_cast<std::uint32_t>(client.right) != r->width || static_cast<std::uint32_t>(client.bottom) != r->height)
            ::SetWindowPos(r->hwnd, nullptr, 0, 0, client.right, client.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static WindowId create_own_window(const WindowDesc& desc) {
    auto* r = new WindowRecord();
    const DWORD style = WS_OVERLAPPEDWINDOW & (desc.resizable ? ~0UL : ~static_cast<DWORD>(WS_THICKFRAME | WS_MAXIMIZEBOX));
    r->high_dpi = desc.high_dpi;
    // without high DPI the window is DPI-unaware: Windows scales it, its client area stays the size in points
    const DPI_AWARENESS_CONTEXT previous = desc.high_dpi ? nullptr : ::SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
    const UINT dpi = desc.high_dpi ? ::GetDpiForSystem() : 96u;
    r->scale = static_cast<float>(dpi) / 96.0f;
    RECT rc{0, 0, static_cast<LONG>(desc.width * r->scale), static_cast<LONG>(desc.height * r->scale)};
    ::AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
    const int wx = desc.positioned ? static_cast<int>(desc.x) : CW_USEDEFAULT;
    const int wy = desc.positioned ? static_cast<int>(desc.y) : CW_USEDEFAULT;
    r->hwnd = ::CreateWindowExW(0, kClass, wide(desc.title).c_str(), style, wx, wy, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (previous != nullptr) (void)::SetThreadDpiAwarenessContext(previous);
    if (r->hwnd == nullptr) { delete r; return 0; }
    // the system DPI is the primary monitor's at sign-in: the window takes the scale of the monitor it opened on
    if (const UINT actual = desc.high_dpi ? ::GetDpiForWindow(r->hwnd) : dpi; actual != 0 && actual != dpi) {
        r->scale = static_cast<float>(actual) / 96.0f;
        RECT ac{0, 0, static_cast<LONG>(desc.width * r->scale), static_cast<LONG>(desc.height * r->scale)};
        ::AdjustWindowRectExForDpi(&ac, style, FALSE, 0, actual);
        ::SetWindowPos(r->hwnd, nullptr, 0, 0, ac.right - ac.left, ac.bottom - ac.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const WindowId id = g_next_id++;
    g_windows[id] = r;
    g_by_hwnd[r->hwnd] = id;
    set_window_background(id, desc.background[0], desc.background[1], desc.background[2]);
    RECT client; ::GetClientRect(r->hwnd, &client);
    r->width = static_cast<std::uint32_t>(client.right); r->height = static_cast<std::uint32_t>(client.bottom);
    if (desc.visible) { r->activated = true; ::ShowWindow(r->hwnd, SW_SHOW); }
    return id;
}

static WindowId make_window(const WindowDesc& desc) {
    const WindowId id = desc.host != nullptr ? create_hosted_window(desc) : desc.cover_displays ? create_cover_window(desc) : create_own_window(desc);
    if (WindowRecord* r = record(id)) r->system_menu_keys = desc.system_menu_keys;
    return id;
}

WindowId create_window(const WindowDesc& desc) {
    return g_running && !batch_mode() ? make_window(desc) : 0;  // batch mode opens no windows
}

WindowId backend::win32_create_hidden_window(const WindowDesc& desc) {
    WindowDesc hidden = desc;
    hidden.visible = false;
    return register_window_class() ? make_window(hidden) : 0;
}

void destroy_window(WindowId id) noexcept {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
    if (r->hwnd != nullptr) {
        g_by_hwnd.erase(r->hwnd);
        r->host_gone = true;
        if (::IsWindow(r->hwnd) != 0) ::DestroyWindow(r->hwnd);
    }
    if (r->background != nullptr) ::DeleteObject(r->background);
    delete r;
    g_windows.erase(id);
}

bool window_hosted(WindowId id) noexcept { const WindowRecord* r = record(id); return r != nullptr && r->parent != nullptr; }
void set_window_title(WindowId id, std::string_view title) { if (auto* r = record(id)) ::SetWindowTextW(r->hwnd, wide(title).c_str()); }
void set_window_position(WindowId id, std::int32_t x, std::int32_t y) {
    if (auto* r = record(id); r != nullptr && r->parent == nullptr) ::SetWindowPos(r->hwnd, nullptr, static_cast<int>(x), static_cast<int>(y), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}
void set_window_size(WindowId id, std::uint32_t w, std::uint32_t h) {
    auto* r = record(id);
    if (r == nullptr || r->parent != nullptr) return;  // a hosted window has its host's size
    RECT rc{0, 0, static_cast<LONG>(w * r->scale), static_cast<LONG>(h * r->scale)};
    ::AdjustWindowRectExForDpi(&rc, static_cast<DWORD>(::GetWindowLongPtrW(r->hwnd, GWL_STYLE)), FALSE, 0, ::GetDpiForWindow(r->hwnd));
    ::SetWindowPos(r->hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
}
void framebuffer_size(WindowId id, std::uint32_t& w, std::uint32_t& h) noexcept { auto* r = record(id); w = r ? r->width : 0; h = r ? r->height : 0; }
float dpi_scale(WindowId id) noexcept { auto* r = record(id); return r ? r->scale : 1.0f; }
NativeSurface native_surface(WindowId id) noexcept { auto* r = record(id); return NativeSurface{r ? static_cast<void*>(r->hwnd) : nullptr, nullptr}; }
void set_window_background(WindowId id, float red, float green, float blue) {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    auto to_byte = [](float v) { return static_cast<BYTE>(v <= 0.0f ? 0 : v >= 1.0f ? 255 : static_cast<int>(v * 255.0f + 0.5f)); };
    if (r->background != nullptr) ::DeleteObject(r->background);
    r->background = ::CreateSolidBrush(RGB(to_byte(red), to_byte(green), to_byte(blue)));
    ::InvalidateRect(r->hwnd, nullptr, TRUE);
}
void show_window(WindowId id, bool show) {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    if (!show) { ::ShowWindow(r->hwnd, SW_HIDE); return; }
    if (r->activated || r->parent != nullptr) { ::ShowWindow(r->hwnd, SW_SHOWNA); return; }
    // the first show: the system grants the foreground to a process the foreground process started, else it flashes the taskbar button
    r->activated = true;
    ::ShowWindow(r->hwnd, SW_SHOW);
    (void)::SetForegroundWindow(r->hwnd);
}
bool window_state(WindowId id, WindowState& out) {
    WindowRecord* r = record(id);
    if (r == nullptr) return false;
    out.visible = ::IsWindowVisible(r->hwnd) != 0;
    out.key = ::GetFocus() == r->hwnd || ::GetForegroundWindow() == r->hwnd;
    out.app_active = ::GetForegroundWindow() == r->hwnd;
    out.occluded = false;
    RECT wr{};
    if (::GetWindowRect(r->hwnd, &wr)) { out.x = static_cast<std::int32_t>(wr.left); out.y = static_cast<std::int32_t>(wr.top); }
    out.scale = r->scale;
    out.width = static_cast<std::uint32_t>(static_cast<float>(r->width) / (r->scale > 0 ? r->scale : 1.0f));
    out.height = static_cast<std::uint32_t>(static_cast<float>(r->height) / (r->scale > 0 ? r->scale : 1.0f));
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    out.display.clear();
    if (::GetMonitorInfoW(::MonitorFromWindow(r->hwnd, MONITOR_DEFAULTTONEAREST), &info)) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, info.szDevice, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) { out.display.resize(static_cast<std::size_t>(n - 1)); ::WideCharToMultiByte(CP_UTF8, 0, info.szDevice, -1, out.display.data(), n, nullptr, nullptr); }
    }
    return true;
}
bool window_place(WindowId id, WindowPlace& out) {
    const WindowRecord* r = record(id);
    RECT outer{};
    if (r == nullptr || r->parent != nullptr || !::GetWindowRect(r->hwnd, &outer)) return false;
    RECT frame{0, 0, 0, 0};
    ::AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(::GetWindowLongPtrW(r->hwnd, GWL_STYLE)), FALSE, 0, ::GetDpiForWindow(r->hwnd));
    out = WindowPlace{};
    out.x = static_cast<std::int32_t>(outer.left);
    out.y = static_cast<std::int32_t>(outer.top);
    out.left = static_cast<std::int32_t>(-frame.left);
    out.top = static_cast<std::int32_t>(-frame.top);
    out.right = static_cast<std::int32_t>(frame.right);
    out.bottom = static_cast<std::int32_t>(frame.bottom);
    out.units = r->scale > 0 ? r->scale : 1.0f;
    out.width = static_cast<std::uint32_t>(static_cast<float>(r->width) / out.units);
    out.height = static_cast<std::uint32_t>(static_cast<float>(r->height) / out.units);
    return true;
}
void focus_window(WindowId id) { if (auto* r = record(id)) ::SetForegroundWindow(r->hwnd); }
bool window_focused(WindowId id) noexcept { auto* r = record(id); return r != nullptr && ::GetForegroundWindow() == r->hwnd; }

// a printable key: the character the current layout gives it, upper case
std::string key_label(Key k) {
    const std::string english = backend::english_key_label(k);
    const bool printable = (k > Key::Space && k <= Key::Z) || (k >= Key::LeftBracket && k <= Key::GraveAccent);
    if (!printable) return english;
    const UINT vk = virtual_key_at(k);
    const UINT ch = vk != 0 ? ::MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0x7FFFu : 0u;
    if (ch <= 32) return english;
    wchar_t w[2] = {static_cast<wchar_t>(ch), 0};
    ::CharUpperBuffW(w, 1);
    char utf8[8] = {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, 1, utf8, sizeof utf8, nullptr, nullptr);
    return n > 0 ? std::string(utf8, static_cast<std::size_t>(n)) : english;
}

std::string keyboard_layout() {
    wchar_t name[KL_NAMELENGTH] = {};
    if (!::GetKeyboardLayoutNameW(name)) return {};
    char utf8[KL_NAMELENGTH * 3] = {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof utf8, nullptr, nullptr);
    return n > 1 ? std::string(utf8, static_cast<std::size_t>(n - 1)) : std::string();
}

WindowMode window_mode(WindowId id) noexcept {
    WindowRecord* r = record(id);
    if (r == nullptr) return WindowMode::Windowed;
    if (r->mode == WindowMode::FullScreenWindow || r->mode == WindowMode::ExclusiveFullScreen) return r->mode;
    return ::IsZoomed(r->hwnd) ? WindowMode::Maximized : WindowMode::Windowed;
}

void set_window_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) {
    WindowRecord* r = record(id);
    if (r == nullptr || r->parent != nullptr) return;  // a hosted window covers its host and nothing else
    const bool full = r->mode == WindowMode::FullScreenWindow || r->mode == WindowMode::ExclusiveFullScreen;
    const bool want_full = mode == WindowMode::FullScreenWindow || mode == WindowMode::ExclusiveFullScreen;
    HMONITOR monitor = ::MonitorFromWindow(r->hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    ::GetMonitorInfoW(monitor, &info);
    if (r->display_switched && mode != WindowMode::ExclusiveFullScreen) {
        ::ChangeDisplaySettingsExW(info.szDevice, nullptr, nullptr, 0, nullptr);
        r->display_switched = false;
    }
    if (want_full) {
        if (!full) {
            r->framed_style = ::GetWindowLongPtrW(r->hwnd, GWL_STYLE);
            r->framed.length = sizeof r->framed;
            ::GetWindowPlacement(r->hwnd, &r->framed);
        }
        if (mode == WindowMode::ExclusiveFullScreen && width != 0 && height != 0) {
            DEVMODEW dm{};
            dm.dmSize = sizeof dm;
            dm.dmPelsWidth = width;
            dm.dmPelsHeight = height;
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
            if (::ChangeDisplaySettingsExW(info.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr) == DISP_CHANGE_SUCCESSFUL) r->display_switched = true;
            ::GetMonitorInfoW(monitor, &info);
        }
        ::SetWindowLongPtrW(r->hwnd, GWL_STYLE, (r->framed_style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP | WS_VISIBLE);
        const RECT& m = info.rcMonitor;
        ::SetWindowPos(r->hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        r->mode = mode;
        return;
    }
    if (full) {
        ::SetWindowLongPtrW(r->hwnd, GWL_STYLE, r->framed_style);
        ::SetWindowPlacement(r->hwnd, &r->framed);
        ::SetWindowPos(r->hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    r->mode = mode;
    if (mode == WindowMode::Maximized) { ::ShowWindow(r->hwnd, SW_MAXIMIZE); return; }
    if (::IsZoomed(r->hwnd)) ::ShowWindow(r->hwnd, SW_RESTORE);
    if (width != 0 && height != 0 && r->scale > 0) set_window_size(id, static_cast<std::uint32_t>(static_cast<float>(width) / r->scale), static_cast<std::uint32_t>(static_cast<float>(height) / r->scale));
}

std::int64_t fixed_refresh_ns(WindowId id) noexcept {
    WindowRecord* r = record(id);
    if (!r || !::IsWindowVisible(r->hwnd) || ::IsIconic(r->hwnd)) return 0;
    const HMONITOR monitor = ::MonitorFromWindow(r->hwnd, MONITOR_DEFAULTTONULL);
    if (!monitor) return 0;
    if (r->timed_monitor == monitor) return r->refresh_ns;
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    if (!::GetMonitorInfoW(monitor, &info)) return 0;
    UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    UINT32 paths = 0, modes = 0;
#if defined(QDC_VIRTUAL_REFRESH_RATE_AWARE)
    flags |= QDC_VIRTUAL_MODE_AWARE | QDC_VIRTUAL_REFRESH_RATE_AWARE;
#endif
    LONG result = ::GetDisplayConfigBufferSizes(flags, &paths, &modes);
    if (result == ERROR_INVALID_PARAMETER && flags != QDC_ONLY_ACTIVE_PATHS) {
        flags = QDC_ONLY_ACTIVE_PATHS;
        result = ::GetDisplayConfigBufferSizes(flags, &paths, &modes);
    }
    if (result != ERROR_SUCCESS) return 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> active(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> config(modes);
    if (::QueryDisplayConfig(flags, &paths, active.data(), &modes, config.data(), nullptr) != ERROR_SUCCESS) return 0;
    r->timed_monitor = monitor;
    r->refresh_ns = 0;
    for (UINT32 i = 0; i < paths; ++i) {
        const auto& path = active[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof source;
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (::DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || ::lstrcmpiW(source.viewGdiDeviceName, info.szDevice) != 0) continue;
#if defined(DISPLAYCONFIG_PATH_BOOST_REFRESH_RATE)
        if ((path.flags & DISPLAYCONFIG_PATH_BOOST_REFRESH_RATE) != 0) return 0;
#endif
        const auto rate = path.targetInfo.refreshRate;
        if (rate.Denominator && rate.Numerator > rate.Denominator)
            r->refresh_ns = (1'000'000'000LL * rate.Denominator + rate.Numerator / 2) / rate.Numerator;
        break;
    }
    return r->refresh_ns;
}

double display_refresh_hz(WindowId id) noexcept {
    WindowRecord* r = record(id);
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    const wchar_t* device = nullptr;
    if (r != nullptr && ::GetMonitorInfoW(::MonitorFromWindow(r->hwnd, MONITOR_DEFAULTTONEAREST), &info)) device = info.szDevice;
    DEVMODEW mode{};
    mode.dmSize = sizeof mode;
    return ::EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1 ?
        static_cast<double>(mode.dmDisplayFrequency) : 0;
}

std::vector<DisplayResolution> display_resolutions(WindowId id) {
    std::vector<DisplayResolution> out;
    WindowRecord* r = record(id);
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    const wchar_t* device = nullptr;
    if (r != nullptr && ::GetMonitorInfoW(::MonitorFromWindow(r->hwnd, MONITOR_DEFAULTTONEAREST), &info)) device = info.szDevice;
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; ::EnumDisplaySettingsW(device, i, &dm); ++i)
        out.push_back(DisplayResolution{dm.dmPelsWidth, dm.dmPelsHeight, static_cast<float>(dm.dmDisplayFrequency)});
    std::sort(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width != b.width ? a.width < b.width : a.height != b.height ? a.height < b.height : a.refresh_hz < b.refresh_hz;
    });
    out.erase(std::unique(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width == b.width && a.height == b.height && a.refresh_hz == b.refresh_hz;
    }), out.end());
    return out;
}

std::vector<DisplayInfo> displays() {
    std::vector<DisplayInfo> out;
    const float sys_scale = static_cast<float>(::GetDpiForSystem()) / 96.0f;
    struct Context { std::vector<DisplayInfo>* list; float scale; } ctx{&out, sys_scale > 0.0f ? sys_scale : 1.0f};
    ::EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM data) -> BOOL {
        auto* c = reinterpret_cast<Context*>(data);
        MONITORINFOEXW info{};
        info.cbSize = sizeof info;
        if (!::GetMonitorInfoW(mon, &info)) return TRUE;
        DisplayInfo d;
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, info.szDevice, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) { d.name.resize(static_cast<std::size_t>(n - 1)); ::WideCharToMultiByte(CP_UTF8, 0, info.szDevice, -1, d.name.data(), n, nullptr, nullptr); }
        d.x = static_cast<std::int32_t>(info.rcWork.left);
        d.y = static_cast<std::int32_t>(info.rcWork.top);
        d.width = info.rcWork.right > info.rcWork.left ? static_cast<std::uint32_t>(info.rcWork.right - info.rcWork.left) : 0u;
        d.height = info.rcWork.bottom > info.rcWork.top ? static_cast<std::uint32_t>(info.rcWork.bottom - info.rcWork.top) : 0u;
        d.scale = c->scale;
        d.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        c->list->push_back(std::move(d));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    std::stable_sort(out.begin(), out.end(), [](const DisplayInfo& a, const DisplayInfo& b) { return a.primary && !b.primary; });
    return out;
}

std::size_t poll_events(std::vector<Event>& out) {
    if (!g_running) return backend::drain_events(out);
    MSG msg;
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) { Event e; e.type = EventType::Quit; push(e); continue; }
        if (msg.hwnd == nullptr && msg.message == kRunOnEventThread) { run_posted_call(msg.lParam); continue; }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    follow_hosts();
    static bool xinput_connected[XUSER_MAX_COUNT] = {};
    for (DWORD i = 0; i < kMaxGamepads && i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE s{};
        GamepadState g;
        if (::XInputGetState(i, &s) != ERROR_SUCCESS) {
            if (xinput_connected[i]) {
                xinput_connected[i] = false;
                Event ev;
                ev.type = EventType::GamepadDisconnected;
                ev.gamepad = static_cast<std::uint32_t>(i);
                push(ev);
            }
            backend::set_gamepad(i, g);
            continue;
        }
        if (!xinput_connected[i]) {
            xinput_connected[i] = true;
            GamepadInfo info;
            info.device_class = DeviceClass::GamepadLetters;
            info.source = GamepadInfoSource::System;
            constexpr char kXInputName[] = "XInput pad";
            std::memcpy(info.name, kXInputName, sizeof kXInputName);
            XINPUT_CAPABILITIES caps{};
            info.rumble = ::XInputGetCapabilities(i, 0, &caps) == ERROR_SUCCESS && (caps.Vibration.wLeftMotorSpeed != 0 || caps.Vibration.wRightMotorSpeed != 0);
            backend::set_gamepad_info(static_cast<std::uint32_t>(i), info);
        }
        static_assert(XINPUT_GAMEPAD_DPAD_UP == kXInputDpadUp && XINPUT_GAMEPAD_DPAD_DOWN == kXInputDpadDown &&
                      XINPUT_GAMEPAD_DPAD_LEFT == kXInputDpadLeft && XINPUT_GAMEPAD_DPAD_RIGHT == kXInputDpadRight &&
                      XINPUT_GAMEPAD_START == kXInputStart && XINPUT_GAMEPAD_BACK == kXInputBack &&
                      XINPUT_GAMEPAD_LEFT_THUMB == kXInputLeftThumb && XINPUT_GAMEPAD_RIGHT_THUMB == kXInputRightThumb &&
                      XINPUT_GAMEPAD_LEFT_SHOULDER == kXInputLeftShoulder && XINPUT_GAMEPAD_RIGHT_SHOULDER == kXInputRightShoulder &&
                      XINPUT_GAMEPAD_A == kXInputA && XINPUT_GAMEPAD_B == kXInputB &&
                      XINPUT_GAMEPAD_X == kXInputX && XINPUT_GAMEPAD_Y == kXInputY);
        g = translate_xinput_gamepad(XInputPadSnapshot{
            s.Gamepad.wButtons,
            s.Gamepad.bLeftTrigger,
            s.Gamepad.bRightTrigger,
            s.Gamepad.sThumbLX,
            s.Gamepad.sThumbLY,
            s.Gamepad.sThumbRX,
            s.Gamepad.sThumbRY,
        });
        backend::set_gamepad(i, g);
    }
    win32_poll_hid_gamepads();
    win32_poll_joysticks();
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept {
    x = y = 0;
    if (backend::injected_mouse_position(id, x, y)) return;
    auto* r = record(id);
    if (r == nullptr) return;
    POINT p; ::GetCursorPos(&p); ::ScreenToClient(r->hwnd, &p);
    x = static_cast<float>(p.x) / r->scale; y = static_cast<float>(p.y) / r->scale;
}
// A mouse message posted to the window's own queue: poll_events dispatches it to the window procedure as the system's.
bool backend::native_post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) {
    const WindowRecord* r = record(id);
    if (r == nullptr) return false;
    const bool left = button == MouseButton::Left, right = button == MouseButton::Right, middle = button == MouseButton::Middle;
    UINT msg = 0;
    if (type == EventType::MouseMove) msg = WM_MOUSEMOVE;
    else if (type == EventType::MouseDown) msg = left ? WM_LBUTTONDOWN : right ? WM_RBUTTONDOWN : middle ? WM_MBUTTONDOWN : 0u;
    else if (type == EventType::MouseUp) msg = left ? WM_LBUTTONUP : right ? WM_RBUTTONUP : middle ? WM_MBUTTONUP : 0u;
    if (msg == 0) return false;
    const auto px = static_cast<WORD>(static_cast<short>(x * r->scale)), py = static_cast<WORD>(static_cast<short>(y * r->scale));
    return ::PostMessageW(r->hwnd, msg, 0, MAKELPARAM(px, py)) != 0;
}
void set_cursor_visible(bool visible) {
    if (visible) {
        if (g_cursor_hide_count > 0) --g_cursor_hide_count;
    } else {
        ++g_cursor_hide_count;
    }
    ::ShowCursor(visible ? TRUE : FALSE);
}
void set_cursor_captured(WindowId id, bool captured) {
    backend::note_cursor_captured(id, captured);
    auto* r = record(id);
    if (r == nullptr) return;
    if (r->captured == captured) return;  // ShowCursor counts its calls
    r->captured = captured;
    if (captured) {
        // moves are read against the client area's centre, and the release puts the cursor back
        ::GetCursorPos(&r->free_at);
        clip_cursor(r);
        RECT rc;
        ::GetClientRect(r->hwnd, &rc);
        POINT c{(rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2};
        ::ClientToScreen(r->hwnd, &c);
        ::SetCursorPos(c.x, c.y);
    } else {
        ::ClipCursor(nullptr);
        ::SetCursorPos(r->free_at.x, r->free_at.y);
    }
    set_cursor_visible(!captured);
}
void backend::native_confine_cursor(WindowId id, bool confined) {
    auto* r = record(id);
    if (r == nullptr) return;
    r->confined = confined;
    if (confined) clip_cursor(r);
    else ::ClipCursor(nullptr);
}
void backend::native_set_cursor_shape(WindowId id, CursorShape shape) {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    r->cursor_shape = shape;
    bool vis = true;
    const CursorMode mode = cursor_mode(id, &vis);
    if (r->captured || mode == CursorMode::Locked || !vis || g_cursor_hide_count > 0) return;
    POINT pt{};
    if (::GetCursorPos(&pt) != 0 && ::WindowFromPoint(pt) == r->hwnd) {
        const LRESULT hit = ::SendMessageW(r->hwnd, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
        if (hit == HTCLIENT) ::SetCursor(win32_cursor(shape));
    }
}
bool backend::native_cursor_hidden() noexcept { return g_cursor_hide_count > 0; }
bool backend::native_cursor_matches_shape(WindowId id) noexcept {
    const WindowRecord* r = record(id);
    if (r == nullptr) return true;
    return ::GetCursor() == win32_cursor(r->cursor_shape);
}
void backend::native_set_secure_input(WindowId id, bool enabled) {
    auto* r = record(id);
    if (r == nullptr || r->hwnd == nullptr) return;
    if (enabled && !r->ime_disabled) {
        r->saved_imc = ::ImmAssociateContext(r->hwnd, nullptr);
        r->ime_disabled = true;
    } else if (!enabled && r->ime_disabled) {
        (void)::ImmAssociateContext(r->hwnd, r->saved_imc);
        r->saved_imc = nullptr;
        r->ime_disabled = false;
    }
}
void set_gamepad_rumble(std::uint32_t index, float low, float high) {
    backend::filter_gamepad_rumble(index, low, high);
    static_assert(hid::kFirstSlot == XUSER_MAX_COUNT);
    if (index >= hid::kFirstSlot) {
        win32_set_hid_rumble(index, low, high);
        return;
    }
    const float cl = (low > 0.0f) ? (low < 1.0f ? low : 1.0f) : 0.0f;
    const float ch = (high > 0.0f) ? (high < 1.0f ? high : 1.0f) : 0.0f;
    XINPUT_VIBRATION v{core::saturate_cast<WORD>(std::round(cl * 65535.0f)), core::saturate_cast<WORD>(std::round(ch * 65535.0f))};
    ::XInputSetState(index, &v);
}

// EmptyClipboard makes the opener's window the owner, and SetClipboardData may fail without one.
HWND clipboard_owner() {
    for (const auto& [id, r] : g_windows) if (r->hwnd != nullptr && ::GetWindowThreadProcessId(r->hwnd, nullptr) == ::GetCurrentThreadId()) return r->hwnd;
    return nullptr;
}

bool clipboard_text(std::string& out) {
    if (!::OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (HANDLE h = ::GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* w = static_cast<const wchar_t*>(::GlobalLock(h))) {
            const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            out.assign(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
            if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
            ::GlobalUnlock(h);
            ok = true;
        }
    }
    ::CloseClipboard();
    return ok;
}
void set_clipboard_text(std::string_view text) {
    const std::wstring w = wide(text);
    if (!::OpenClipboard(clipboard_owner())) return;
    ::EmptyClipboard();
    HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (h != nullptr) {
        if (void* p = ::GlobalLock(h)) { std::memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t)); ::GlobalUnlock(h); ::SetClipboardData(CF_UNICODETEXT, h); }
    }
    ::CloseClipboard();
}
bool set_clipboard_picture(const ClipboardPicture& picture, std::string& error) {
    const std::size_t pixels = static_cast<std::size_t>(picture.width) * picture.height;
    if (pixels == 0 || picture.rgba.size() != pixels * 4 || picture.png.empty()) { error = "the picture is empty"; return false; }
    const auto put = [](UINT format, std::size_t size, const auto& fill) {
        HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE, size);
        if (h == nullptr) return false;
        auto* to = static_cast<std::uint8_t*>(::GlobalLock(h));
        if (to != nullptr) { fill(to); ::GlobalUnlock(h); }
        if (to != nullptr && ::SetClipboardData(format, h) != nullptr) return true;
        ::GlobalFree(h);
        return false;
    };
    if (!::OpenClipboard(clipboard_owner())) { error = "another program holds the clipboard"; return false; }
    ::EmptyClipboard();
    // browsers and image editors read "PNG", the others the bitmap
    const bool png = put(::RegisterClipboardFormatW(L"PNG"), picture.png.size(), [&](std::uint8_t* to) { std::memcpy(to, picture.png.data(), picture.png.size()); });
    const bool bitmap = put(CF_DIB, sizeof(BITMAPINFOHEADER) + pixels * 4, [&](std::uint8_t* to) {
        BITMAPINFOHEADER head{};
        head.biSize = sizeof head;
        head.biWidth = static_cast<LONG>(picture.width);
        head.biHeight = static_cast<LONG>(picture.height);
        head.biPlanes = 1;
        head.biBitCount = 32;
        head.biCompression = BI_RGB;
        std::memcpy(to, &head, sizeof head);
        to += sizeof head;
        for (std::uint32_t y = picture.height; y-- > 0;) {
            const std::uint8_t* from = picture.rgba.data() + static_cast<std::size_t>(y) * picture.width * 4;
            for (std::uint32_t x = 0; x < picture.width; ++x, from += 4, to += 4) { to[0] = from[2]; to[1] = from[1]; to[2] = from[0]; to[3] = 255; }
        }
    });
    ::CloseClipboard();
    if (!png && !bitmap) error = "the clipboard did not take the picture";
    return png || bitmap;
}

}  // namespace jage::platform
