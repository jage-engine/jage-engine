#pragma once
// Xlib, XInput 2 and XRandR as this layer uses them: their types as their headers define them, their functions loaded at run time.
#include <string>
#include <string_view>

#include "jage/platform/library.hpp"

namespace jage::platform::x11 {

struct XDisplay;
struct XImContext;
struct XImMethod;
using XId = unsigned long;
using XWindow = XId;
using XAtom = unsigned long;
using XTime = unsigned long;
using XKeySym = XId;
using XKeyCode = unsigned char;
using XIC = XImContext*;
using XIM = XImMethod*;
struct XGraphicsContext;
using XGraphics = XGraphicsContext*;

constexpr XTime kCurrentTime = 0;
constexpr int kTrue = 1, kFalse = 0;
constexpr int kSuccess = 0;
constexpr XAtom kAnyPropertyType = 0;
constexpr int kPropModeReplace = 0;

// the predefined atoms of Xatom.h
constexpr XAtom kAtomAtom = 4;
constexpr XAtom kAtomCardinal = 6;
constexpr XAtom kAtomResourceManager = 23;
constexpr XAtom kAtomString = 31;
constexpr XAtom kAtomWindow = 33;

enum XEventType : int {
    kKeyPress = 2, kKeyRelease = 3, kButtonPress = 4, kButtonRelease = 5, kMotionNotify = 6, kEnterNotify = 7, kLeaveNotify = 8,
    kFocusIn = 9, kFocusOut = 10, kExpose = 12, kDestroyNotify = 17, kUnmapNotify = 18, kMapNotify = 19, kConfigureNotify = 22, kPropertyNotify = 28,
    kSelectionClear = 29, kSelectionRequest = 30, kSelectionNotify = 31, kClientMessage = 33, kMappingNotify = 34, kGenericEvent = 35
};
constexpr long kKeyPressMask = 1L << 0, kKeyReleaseMask = 1L << 1, kButtonPressMask = 1L << 2, kButtonReleaseMask = 1L << 3;
constexpr long kEnterWindowMask = 1L << 4, kLeaveWindowMask = 1L << 5, kPointerMotionMask = 1L << 6;
constexpr long kExposureMask = 1L << 15, kStructureNotifyMask = 1L << 17, kSubstructureNotifyMask = 1L << 19, kSubstructureRedirectMask = 1L << 20;
constexpr long kFocusChangeMask = 1L << 21, kPropertyChangeMask = 1L << 22;
constexpr unsigned kShiftMask = 1u << 0, kLockMask = 1u << 1, kControlMask = 1u << 2, kMod1Mask = 1u << 3, kMod4Mask = 1u << 6, kButton1Mask = 1u << 8;
constexpr int kNotifyNormal = 0, kNotifyGrab = 1, kNotifyUngrab = 2;  // XCrossingEvent::mode, XFocusChangeEvent::mode
constexpr int kNotifyInferior = 2, kNotifyPointer = 5;                // ::detail
constexpr int kPropertyNewValue = 0, kPropertyDelete = 1;             // XPropertyEvent::state

struct XAnyEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; };
struct XKeyEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow window, root, subwindow; XTime time;
    int x, y, x_root, y_root; unsigned state, keycode; int same_screen;
};
struct XButtonEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow window, root, subwindow; XTime time;
    int x, y, x_root, y_root; unsigned state, button; int same_screen;
};
struct XMotionEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow window, root, subwindow; XTime time;
    int x, y, x_root, y_root; unsigned state; char is_hint; int same_screen;
};
struct XCrossingEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow window, root, subwindow; XTime time;
    int x, y, x_root, y_root, mode, detail, same_screen, focus; unsigned state;
};
struct XFocusChangeEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; int mode, detail; };
struct XConfigureEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow event, window;
    int x, y, width, height, border_width; XWindow above; int override_redirect;
};
struct XMapEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow event, window; int override_redirect; };
struct XPropertyEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; XAtom atom; XTime time; int state; };
struct XSelectionClearEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; XAtom selection; XTime time; };
struct XSelectionRequestEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow owner, requestor; XAtom selection, target, property; XTime time;
};
struct XSelectionEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow requestor; XAtom selection, target, property; XTime time; };
struct XClientMessageEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; XAtom message_type; int format;
    union { char b[20]; short s[10]; long l[5]; } data;
};
struct XMappingEvent { int type; unsigned long serial; int send_event; XDisplay* display; XWindow window; int request, first_keycode, count; };
struct XGenericEventCookie { int type; unsigned long serial; int send_event; XDisplay* display; int extension, evtype; unsigned cookie; void* data; };
struct XkbStateEvent { int type; unsigned long serial; int send_event; XDisplay* display; XTime time; int xkb_type, device; unsigned changed; int group; };
union XEvent {
    int type;
    XAnyEvent xany;
    XKeyEvent xkey;
    XButtonEvent xbutton;
    XMotionEvent xmotion;
    XCrossingEvent xcrossing;
    XFocusChangeEvent xfocus;
    XConfigureEvent xconfigure;
    XMapEvent xmap;
    XPropertyEvent xproperty;
    XSelectionClearEvent xselectionclear;
    XSelectionRequestEvent xselectionrequest;
    XSelectionEvent xselection;
    XClientMessageEvent xclient;
    XMappingEvent xmapping;
    XGenericEventCookie xcookie;
    XkbStateEvent xkb;
    long pad[24];
};
static_assert(sizeof(XEvent) == 24 * sizeof(long));

struct XErrorEvent { int type; XDisplay* display; XId resourceid; unsigned long serial; unsigned char error_code, request_code, minor_code; };
struct XSetWindowAttributes {
    XId background_pixmap; unsigned long background_pixel; XId border_pixmap; unsigned long border_pixel; int bit_gravity, win_gravity, backing_store;
    unsigned long backing_planes, backing_pixel; int save_under; long event_mask, do_not_propagate_mask; int override_redirect; XId colormap, cursor;
};
constexpr unsigned long kCWBackPixel = 1ul << 1, kCWBorderPixel = 1ul << 3, kCWBitGravity = 1ul << 4, kCWEventMask = 1ul << 11;
constexpr int kNorthWestGravity = 1;
constexpr unsigned kInputOutput = 1, kInputOnly = 2;
struct XVisual { void* ext_data; XId visualid; int c_class; unsigned long red_mask, green_mask, blue_mask; int bits_per_rgb, map_entries; };
struct XImage {
    int width, height, xoffset, format; char* data; int byte_order, bitmap_unit, bitmap_bit_order, bitmap_pad, depth, bytes_per_line, bits_per_pixel;
    unsigned long red_mask, green_mask, blue_mask; char* obdata; void* functions[6];  // XInitImage fills them
};
constexpr int kZPixmap = 2, kLsbFirst = 0;
struct XSizeHints {
    long flags; int x, y, width, height, min_width, min_height, max_width, max_height, width_inc, height_inc;
    struct { int x, y; } min_aspect, max_aspect;
    int base_width, base_height, win_gravity;
};
constexpr long kUSPosition = 1L << 0, kPPosition = 1L << 2, kPMinSize = 1L << 4, kPMaxSize = 1L << 5;
struct XWMHints { long flags; int input, initial_state; XId icon_pixmap; XWindow icon_window; int icon_x, icon_y; XId icon_mask, window_group; };
constexpr long kInputHint = 1L << 0, kStateHint = 1L << 1;
constexpr int kNormalState = 1, kIconicState = 3;
struct XClassHint { char* res_name; char* res_class; };
struct XColor { unsigned long pixel; unsigned short red, green, blue; char flags, pad; };
struct XImCallback { char* client_data; void (*callback)(void* im_or_ic, char* client_data, char* call_data); };
constexpr long kXimPreeditNothing = 0x0008L, kXimStatusNothing = 0x0400L;
constexpr int kXBufferOverflow = -1, kXLookupChars = 2, kXLookupBoth = 4;

// XKB: a keyboard's key names and its groups
constexpr unsigned kXkbUseCoreKbd = 0x0100;
constexpr unsigned kXkbKeyNamesMask = 1u << 9, kXkbKeyAliasesMask = 1u << 10, kXkbGroupNamesMask = 1u << 12;
constexpr int kXkbNewKeyboardNotify = 0, kXkbMapNotify = 1, kXkbStateNotify = 2;
constexpr unsigned long kXkbGroupStateMask = 1ul << 4;
struct XkbKeyName { char name[4]; };
struct XkbKeyAlias { char real[4], alias[4]; };
struct XkbNames {
    XAtom keycodes, geometry, symbols, types, compat, vmods[16], indicators[32], groups[4];
    XkbKeyName* keys; XkbKeyAlias* key_aliases; XAtom* radio_groups; XAtom phys_symbols; unsigned char num_keys, num_key_aliases; unsigned short num_rg;
};
struct XkbDesc {
    XDisplay* display; unsigned short flags, device_spec; XKeyCode min_key_code, max_key_code;
    void* ctrls; void* server; void* map; void* indicators; XkbNames* names; void* compat; void* geom;
};
struct XkbState { unsigned char group, locked_group; unsigned short base_group, latched_group; unsigned char mods[9]; unsigned short ptr_buttons; };

// XInput 2: the pointer's motion before the cursor is placed
constexpr int kXiAllDevices = 0, kXiAllMasterDevices = 1, kXiButtonPress = 4, kXiButtonRelease = 5, kXiMotion = 6, kXiHierarchyChanged = 11, kXiRawMotion = 17, kXiSlavePointer = 3, kXiValuatorClass = 2, kXiModeAbsolute = 1;
struct XiEventMask { int deviceid, mask_len; unsigned char* mask; };
struct XiValuatorState { int mask_len; unsigned char* mask; double* values; };
struct XiRawEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; int extension, evtype; XTime time; int deviceid, sourceid, detail, flags;
    XiValuatorState valuators; double* raw_values;
};
struct XiValuatorClass { int type, sourceid, number; XAtom label; double min, max, value; int resolution, mode; };
struct XiState { int base, latched, locked, effective; };
struct XiButtonState { int mask_len; unsigned char* mask; };
struct XiDeviceEvent {
    int type; unsigned long serial; int send_event; XDisplay* display; int extension, evtype; XTime time; int deviceid, sourceid, detail;
    XWindow root, event, child; double root_x, root_y, event_x, event_y; int flags; XiButtonState buttons; XiValuatorState valuators; XiState mods, group;
};
struct XiDeviceInfo { int deviceid; char* name; int use, attachment, enabled, num_classes; XiValuatorClass** classes; };

// XRandR 1.5: the monitors and their modes
struct XrrMonitor { XAtom name; int primary, automatic, noutput, x, y, width, height, mwidth, mheight; XId* outputs; };
struct XrrMode {
    XId id; unsigned width, height; unsigned long dot_clock; unsigned h_sync_start, h_sync_end, h_total, h_skew, v_sync_start, v_sync_end, v_total;
    char* name; unsigned name_length; unsigned long flags;
};
struct XrrResources { XTime timestamp, config_timestamp; int ncrtc; XId* crtcs; int noutput; XId* outputs; int nmode; XrrMode* modes; };
struct XrrOutput {
    XTime timestamp; XId crtc; char* name; int name_len; unsigned long mm_width, mm_height; unsigned short connection, subpixel_order;
    int ncrtc; XId* crtcs; int nclone; XId* clones; int nmode, npreferred; XId* modes;
};
constexpr unsigned long kXrrInterlace = 0x10, kXrrDoubleScan = 0x20;
constexpr int kXrrScreenChangeMask = 1 << 0, kXrrCrtcChangeMask = 1 << 1, kXrrOutputChangeMask = 1 << 2;

using XErrorHandler = int (*)(XDisplay*, XErrorEvent*);
using XIOErrorHandler = int (*)(XDisplay*);
using XIOErrorExitHandler = void (*)(XDisplay*, void*);

#define JAGE_X11_FUNCTIONS(X)                                                                                                          \
    X(int, XInitThreads, (void))                                                                                                       \
    X(XDisplay*, XOpenDisplay, (const char*))                                                                                          \
    X(int, XCloseDisplay, (XDisplay*))                                                                                                 \
    X(XErrorHandler, XSetErrorHandler, (XErrorHandler))                                                                                \
    X(XIOErrorHandler, XSetIOErrorHandler, (XIOErrorHandler))                                                                          \
    X(int, XConnectionNumber, (XDisplay*))                                                                                             \
    X(int, XDefaultScreen, (XDisplay*))                                                                                                \
    X(XWindow, XDefaultRootWindow, (XDisplay*))                                                                                        \
    X(XId, XDefaultColormap, (XDisplay*, int))                                                                                         \
    X(int, XDisplayWidth, (XDisplay*, int))                                                                                            \
    X(int, XDisplayHeight, (XDisplay*, int))                                                                                           \
    X(int, XPending, (XDisplay*))                                                                                                      \
    X(int, XNextEvent, (XDisplay*, XEvent*))                                                                                           \
    X(int, XCheckTypedWindowEvent, (XDisplay*, XWindow, int, XEvent*))                                                                 \
    X(int, XCheckIfEvent, (XDisplay*, XEvent*, int (*)(XDisplay*, XEvent*, char*), char*))                                             \
    X(int, XSendEvent, (XDisplay*, XWindow, int, long, XEvent*))                                                                       \
    X(int, XFlush, (XDisplay*))                                                                                                        \
    X(int, XSync, (XDisplay*, int))                                                                                                    \
    X(int, XFree, (void*))                                                                                                             \
    X(XAtom, XInternAtom, (XDisplay*, const char*, int))                                                                               \
    X(char*, XGetAtomName, (XDisplay*, XAtom))                                                                                         \
    X(XWindow, XCreateWindow, (XDisplay*, XWindow, int, int, unsigned, unsigned, unsigned, int, unsigned, void*, unsigned long, XSetWindowAttributes*)) \
    X(int, XDestroyWindow, (XDisplay*, XWindow))                                                                                       \
    X(int, XMapRaised, (XDisplay*, XWindow))                                                                                           \
    X(int, XRaiseWindow, (XDisplay*, XWindow))                                                                                         \
    X(int, XWithdrawWindow, (XDisplay*, XWindow, int))                                                                                 \
    X(int, XResizeWindow, (XDisplay*, XWindow, unsigned, unsigned))                                                                    \
    X(int, XMoveWindow, (XDisplay*, XWindow, int, int))                                                                                \
    X(int, XMoveResizeWindow, (XDisplay*, XWindow, int, int, unsigned, unsigned))                                                      \
    X(int, XSelectInput, (XDisplay*, XWindow, long))                                                                                   \
    X(int, XSetWindowBackground, (XDisplay*, XWindow, unsigned long))                                                                  \
    X(int, XClearWindow, (XDisplay*, XWindow))                                                                                         \
    X(int, XAllocColor, (XDisplay*, XId, XColor*))                                                                                     \
    X(int, XSetInputFocus, (XDisplay*, XWindow, int, XTime))                                                                           \
    X(int, XTranslateCoordinates, (XDisplay*, XWindow, XWindow, int, int, int*, int*, XWindow*))                                       \
    X(int, XQueryPointer, (XDisplay*, XWindow, XWindow*, XWindow*, int*, int*, int*, int*, unsigned*))                                 \
    X(int, XWarpPointer, (XDisplay*, XWindow, XWindow, int, int, unsigned, unsigned, int, int))                                        \
    X(int, XGrabPointer, (XDisplay*, XWindow, int, unsigned, int, int, XWindow, XId, XTime))                                           \
    X(int, XUngrabPointer, (XDisplay*, XTime))                                                                                         \
    X(XId, XCreateFontCursor, (XDisplay*, unsigned))                                                                                   \
    X(XId, XCreateBitmapFromData, (XDisplay*, XWindow, const char*, unsigned, unsigned))                                               \
    X(XId, XCreatePixmapCursor, (XDisplay*, XId, XId, XColor*, XColor*, unsigned, unsigned))                                           \
    X(int, XFreePixmap, (XDisplay*, XId))                                                                                              \
    X(int, XFreeCursor, (XDisplay*, XId))                                                                                              \
    X(int, XDefineCursor, (XDisplay*, XWindow, XId))                                                                                   \
    X(int, XChangeProperty, (XDisplay*, XWindow, XAtom, XAtom, int, int, const unsigned char*, int))                                   \
    X(int, XDeleteProperty, (XDisplay*, XWindow, XAtom))                                                                               \
    X(int, XGetWindowProperty, (XDisplay*, XWindow, XAtom, long, long, int, XAtom, XAtom*, int*, unsigned long*, unsigned long*, unsigned char**)) \
    X(int, XSetWMProtocols, (XDisplay*, XWindow, XAtom*, int))                                                                         \
    X(void, XSetWMNormalHints, (XDisplay*, XWindow, XSizeHints*))                                                                      \
    X(void, Xutf8SetWMProperties, (XDisplay*, XWindow, const char*, const char*, char**, int, XSizeHints*, XWMHints*, XClassHint*))    \
    X(char*, XResourceManagerString, (XDisplay*))                                                                                      \
    X(int, XSetSelectionOwner, (XDisplay*, XAtom, XWindow, XTime))                                                                     \
    X(XWindow, XGetSelectionOwner, (XDisplay*, XAtom))                                                                                 \
    X(int, XConvertSelection, (XDisplay*, XAtom, XAtom, XAtom, XWindow, XTime))                                                        \
    X(int, XSupportsLocale, (void))                                                                                                    \
    X(char*, XSetLocaleModifiers, (const char*))                                                                                       \
    X(XIM, XOpenIM, (XDisplay*, void*, char*, char*))                                                                                  \
    X(int, XCloseIM, (XIM))                                                                                                            \
    X(char*, XSetIMValues, (XIM, ...))                                                                                                 \
    X(XIC, XCreateIC, (XIM, ...))                                                                                                      \
    X(void, XDestroyIC, (XIC))                                                                                                         \
    X(char*, XGetICValues, (XIC, ...))                                                                                                 \
    X(void, XSetICFocus, (XIC))                                                                                                        \
    X(void, XUnsetICFocus, (XIC))                                                                                                      \
    X(int, XFilterEvent, (XEvent*, XWindow))                                                                                           \
    X(int, Xutf8LookupString, (XIC, XKeyEvent*, char*, int, XKeySym*, int*))                                                           \
    X(int, XLookupString, (XKeyEvent*, char*, int, XKeySym*, void*))                                                                   \
    X(void, XConvertCase, (XKeySym, XKeySym*, XKeySym*))                                                                               \
    X(int, XRefreshKeyboardMapping, (XMappingEvent*))                                                                                  \
    X(int, XQueryExtension, (XDisplay*, const char*, int*, int*, int*))                                                                \
    X(int, XGetEventData, (XDisplay*, XGenericEventCookie*))                                                                           \
    X(void, XFreeEventData, (XDisplay*, XGenericEventCookie*))                                                                         \
    X(int, XkbQueryExtension, (XDisplay*, int*, int*, int*, int*, int*))                                                               \
    X(int, XkbSelectEventDetails, (XDisplay*, unsigned, unsigned, unsigned long, unsigned long))                                       \
    X(int, XkbSelectEvents, (XDisplay*, unsigned, unsigned, unsigned))                                                                 \
    X(int, XkbSetDetectableAutoRepeat, (XDisplay*, int, int*))                                                                         \
    X(XKeySym, XkbKeycodeToKeysym, (XDisplay*, XKeyCode, int, int))                                                                    \
    X(XkbDesc*, XkbGetMap, (XDisplay*, unsigned, unsigned))                                                                            \
    X(int, XkbGetNames, (XDisplay*, unsigned, XkbDesc*))                                                                               \
    X(void, XkbFreeKeyboard, (XkbDesc*, unsigned, int))                                                                                \
    X(int, XkbGetState, (XDisplay*, unsigned, XkbState*))

// what the message box draws with
#define JAGE_X11_DRAW_FUNCTIONS(X)                                                                                                     \
    X(XGraphics, XCreateGC, (XDisplay*, XId, unsigned long, void*))                                                                    \
    X(int, XFreeGC, (XDisplay*, XGraphics))                                                                                            \
    X(int, XSetForeground, (XDisplay*, XGraphics, unsigned long))                                                                      \
    X(XId, XLoadFont, (XDisplay*, const char*))                                                                                        \
    X(int, XSetFont, (XDisplay*, XGraphics, XId))                                                                                      \
    X(int, XFillRectangle, (XDisplay*, XId, XGraphics, int, int, unsigned, unsigned))                                                  \
    X(int, XDrawRectangle, (XDisplay*, XId, XGraphics, int, int, unsigned, unsigned))                                                  \
    X(int, XDrawString, (XDisplay*, XId, XGraphics, int, int, const char*, int))                                                       \
    X(int, XSetTransientForHint, (XDisplay*, XWindow, XWindow))                                                                        \
    X(XId, XCreatePixmap, (XDisplay*, XId, unsigned, unsigned, unsigned))                                                              \
    X(int, XSetWindowBackgroundPixmap, (XDisplay*, XWindow, XId))                                                                      \
    X(int, XInitImage, (XImage*))                                                                                                      \
    X(int, XPutImage, (XDisplay*, XId, XGraphics, XImage*, int, int, int, int, unsigned, unsigned))                                    \
    X(XVisual*, XDefaultVisual, (XDisplay*, int))                                                                                      \
    X(int, XDefaultDepth, (XDisplay*, int))

#define JAGE_X11_INPUT_FUNCTIONS(X)                                        \
    X(int, XIQueryVersion, (XDisplay*, int*, int*))                        \
    X(int, XISelectEvents, (XDisplay*, XWindow, XiEventMask*, int))        \
    X(XiDeviceInfo*, XIQueryDevice, (XDisplay*, int, int*))                \
    X(void, XIFreeDeviceInfo, (XiDeviceInfo*))                             \
    X(int, XIGetProperty, (XDisplay*, int, XAtom, long, long, int, XAtom, XAtom*, int*, unsigned long*, unsigned long*, unsigned char**))

#define JAGE_X11_RANDR_FUNCTIONS(X)                                        \
    X(int, XRRQueryExtension, (XDisplay*, int*, int*))                     \
    X(int, XRRQueryVersion, (XDisplay*, int*, int*))                       \
    X(void, XRRSelectInput, (XDisplay*, XWindow, int))                     \
    X(int, XRRUpdateConfiguration, (XEvent*))                              \
    X(XrrMonitor*, XRRGetMonitors, (XDisplay*, XWindow, int, int*))        \
    X(void, XRRFreeMonitors, (XrrMonitor*))                                \
    X(XrrResources*, XRRGetScreenResourcesCurrent, (XDisplay*, XWindow))   \
    X(void, XRRFreeScreenResources, (XrrResources*))                       \
    X(XrrOutput*, XRRGetOutputInfo, (XDisplay*, XrrResources*, XId))       \
    X(void, XRRFreeOutputInfo, (XrrOutput*))

struct Api {
#define JAGE_X11_MEMBER(result, name, parameters) result (*name) parameters = nullptr;
    JAGE_X11_FUNCTIONS(JAGE_X11_MEMBER)
    JAGE_X11_DRAW_FUNCTIONS(JAGE_X11_MEMBER)
    JAGE_X11_INPUT_FUNCTIONS(JAGE_X11_MEMBER)
    JAGE_X11_RANDR_FUNCTIONS(JAGE_X11_MEMBER)
#undef JAGE_X11_MEMBER
    void (*XSetIOErrorExitHandler)(XDisplay*, XIOErrorExitHandler, void*) = nullptr;  // libX11 1.7; null before it
    bool has_input = false, has_randr = false;  // libXi and libXrandr, whose absence costs raw motion and the monitors' names
    Library x11, xi, xrandr;
    std::string error;  // why libX11 cannot be used; empty when it can
};

// Xft.dpi of the server's resources as pixels per point, where every desktop writes its scale: 96 dots are one point per pixel.
[[nodiscard]] float scale_of(std::string_view resources);

// Loaded on the first call and kept; with a non-empty `error` no function may be called.
[[nodiscard]] const Api& api();

}  // namespace jage::platform::x11
