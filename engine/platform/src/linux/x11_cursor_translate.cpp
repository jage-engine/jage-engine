#include "x11_cursor_translate.hpp"

namespace jage::platform::x11 {

CursorMapping cursor_mapping(CursorShape shape) noexcept {
    // Standard X11/cursorfont.h glyph numbers and freedesktop/Xcursor theme names.
    switch (shape) {
        case CursorShape::Arrow: return {68u, "default", "left_ptr"};
        case CursorShape::Text: return {152u, "text", "xterm"};
        case CursorShape::Hand: return {60u, "pointer", "hand2"};
        case CursorShape::ResizeHorizontal: return {108u, "ew-resize", "sb_h_double_arrow"};
        case CursorShape::ResizeVertical: return {116u, "ns-resize", "sb_v_double_arrow"};
        case CursorShape::ResizeDiagNWSE: return {134u, "nwse-resize", "top_left_corner"};
        case CursorShape::ResizeDiagNESW: return {136u, "nesw-resize", "top_right_corner"};
        case CursorShape::Move: return {52u, "move", "fleur"};
        case CursorShape::NotAllowed: return {0u, "not-allowed", "X_cursor"};
        case CursorShape::Crosshair: return {34u, "crosshair", "cross"};
        case CursorShape::Pen: return {86u, "pencil", "crosshair"};
        case CursorShape::Pin: return {34u, "pin", "crosshair"};
        case CursorShape::Count: break;
    }
    return {68u, "default", "left_ptr"};
}

}  // namespace jage::platform::x11
