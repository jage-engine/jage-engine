#pragma once
#include <span>
#include <string>
#include <string_view>

#include "jage/core/lifetime.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

// The editor's icon set: stroke icons on a 16-unit grid drawn as vectors by the UI painter, in the element's text colour.
namespace jage::editor {

enum class Icon : std::uint8_t {
    Play, Pause, Step, Hand, Select, Move, Rotate, Scale, Pivot, Center, Global, Local, Focus,
    Undo, Redo, Save, Layout, Plus, Close, Undock, ChevronRight, ChevronDown, Search, Eye, EyeOff,
    Entity, Prefab, Folder, Trash, Refresh, CsgCombine, CsgAdd, CsgSubtract, CsgIntersect, Rect, Transform, Snap, Help, Annotate, Terrain, Lock, Unlock, Arrow, Freehand, Surface, Align, WorldGrid, Scene, More, ChevronUp, List, Grid, Spline, Camera, PlayFromView, Brush, Trees, StepBack, ChangeBack, ChangeForward,
    Line, Fill, Eraser, Eyedropper, TurnLeft, TurnRight, MirrorX, MirrorY,
};

[[nodiscard]] std::span<const Icon> all_icons() noexcept;
[[nodiscard]] std::string_view icon_name(Icon icon) noexcept;  // "play", "chevron-right", ...
// Draws the icon centred in `r` at `size` points (strokes scale with it).
void draw_icon(ui::DrawList& out, Icon icon, const ui::Rect& r, const ui::Color& color, float size);
// A Button that shows only an icon: class jage-icon-btn, the tooltip as its accessible name, attribute icon.
ui::Element& add_icon_button(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view tooltip, std::string_view classes = {});
// A Dropdown that looks like add_icon_button: its comma-separated `choices` open as a menu at least `menu_width` wide (class jage-icon-menu).
ui::Element& add_icon_menu(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view tooltip, std::string_view choices, float menu_width);
// A Button with an icon before its text (class jage-btn--icon).
ui::Element& add_icon_text_button(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view text, std::string_view tooltip, std::string_view classes = {});
// A non-interactive glyph (class jage-icon).
ui::Element& add_icon(ui::Element& parent JAGE_LIFETIMEBOUND, Icon icon, std::string_view classes = {});
void set_icon(ui::Element& glyph, Icon icon);  // another drawing for a glyph that stays
// A segmented group (class jage-segment): its first and last buttons take the rounded ends.
void segment_ends(ui::Element& group);
// The tooltip of a command button: its title and the shortcut in this platform's spelling.
[[nodiscard]] std::string command_tooltip(std::string_view command, std::string_view place = {});

}  // namespace jage::editor
