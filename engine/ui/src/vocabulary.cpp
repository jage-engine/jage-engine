#include "jage/ui/vocabulary.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/stylesheet.hpp"

namespace jage::ui {
namespace {

template <class E> constexpr std::uint8_t v(E e) noexcept { return static_cast<std::uint8_t>(e); }

// ---- attributes ---------------------------------------------------------

constexpr WordValue kPicking[] = {
    {"position", 1, "The element takes the pointer."},
    {"ignore", 0, "The pointer goes through to what lies behind."},
    {"true", 1, "The same as position."},
    {"false", 0, "The same as ignore."},
};
constexpr WordValue kScrollMode[] = {
    {"vertical", v(ScrollMode::Vertical), "The content is as wide as the view and scrolls up and down."},
    {"horizontal", v(ScrollMode::Horizontal), "The content stands in a row and scrolls sideways."},
    {"both", v(ScrollMode::Both), "The content scrolls both ways."},
};
static_assert(kScrollMode[0].value == 0 && kScrollMode[1].value == 1 && kScrollMode[2].value == 2, "a row of kScrollMode stands at its ScrollMode");
constexpr WordValue kScrollbar[] = {
    {"auto", v(ScrollbarMode::Auto), "The bar shows while there is something to scroll."},
    {"always", v(ScrollbarMode::Always), "The bar always shows."},
    {"hidden", v(ScrollbarMode::Hidden), "The bar never shows; the content still scrolls."},
};
constexpr WordValue kTouchScroll[] = {
    {"clamped", v(TouchScrollMode::Clamped), "A finger stops at the ends of the content."},
    {"elastic", v(TouchScrollMode::Elastic), "A finger pulls the content past its end and it springs back."},
    {"unrestricted", v(TouchScrollMode::Unrestricted), "A finger moves the content without an end."},
};
constexpr WordValue kNavigation[] = {
    {"back", v(ButtonNavigation::Back), "A press goes one step back, as Escape does."},
    {"tab", v(ButtonNavigation::Tab), "The button is one of the page's tabs: Tab and the shoulder buttons move between them."},
};
constexpr WordValue kRole[] = {
    {"heading", 0, "A heading."},
    {"text", 0, "Text to read."},
    {"notice", 0, "A text that tells what just happened."},
    {"button", 0, "A button."},
    {"tab", 0, "One of a page's tabs."},
    {"toggle", 0, "A switch."},
    {"slider", 0, "A slider."},
    {"choice", 0, "A list to choose from."},
    {"field", 0, "A field to type into."},
    {"binding", 0, "A key or button the player can change."},
    {"image", 0, "A picture; alt says what it shows."},
    {"document", 0, "A long text such as the credits, read as one part."},
    {"presentation", 0, "Decoration: the screen reader leaves it and what it holds out."},
};
constexpr WordValue kEvidenceKind[] = {
    {"button", 0, "A button."},
    {"toggle", 0, "A switch."},
    {"slider", 0, "A slider."},
    {"stepper", 0, "Buttons that move a value by one step."},
    {"cycle", 0, "A button that goes through a list of values."},
    {"dropdown", 0, "A list to choose from."},
    {"text-field", 0, "A field to type into."},
    {"tab", 0, "One of a page's tabs."},
};

constexpr std::string_view kScrollers = "VisualElement TextField ScrollView ListView";
constexpr std::string_view kGlyphHolders = "InputGlyph InputPrompt";
constexpr std::string_view kFields = "TextField NumberField";
constexpr std::string_view kRanges = "NumberField Slider ProgressBar";
constexpr std::string_view kSteppers = "VisualElement Button";

constexpr AttributeInfo kAttributes[] = {
    {"action", "InputPrompt", AttributeKind::Text, {}, "The input action whose key or button the prompt shows."},
    {"alt", "", AttributeKind::Text, {}, "What a screen reader says in place of the element's text; a key of the localisation tables is translated."},
    {"aria-label", "", AttributeKind::Text, {}, "The element's name in the accessibility report of jage ui evidence."},
    {"bind", "", AttributeKind::Binding, {}, "The path of the value in the document's data that the element shows, and changes where the player can."},
    {"bind-loc", "", AttributeKind::Binding, {}, "The path of a localisation key in the document's data; the text follows the language."},
    {"bind-loc-audio", "", AttributeKind::Binding, {}, "The path of the localisation key of a sound in the document's data."},
    {"bind-loc-font", "", AttributeKind::Binding, {}, "The path of the localisation key of a font in the document's data."},
    {"bind-loc-sprite", "", AttributeKind::Binding, {}, "The path of the localisation key of a picture in the document's data."},
    {"bind-loc-video", "", AttributeKind::Binding, {}, "The path of the localisation key of a video in the document's data."},
    {"bind-selected", "ListView", AttributeKind::Binding, {}, "The path in the document's data that holds the number of the selected row."},
    {"checked", "", AttributeKind::Boolean, {}, "Whether a Toggle is on. Any other element takes the state :checked with it."},
    {"choices", "Dropdown", AttributeKind::Text, {}, "The texts to choose from between commas; a comma inside a text is written as \\,."},
    {"class", "", AttributeKind::Classes, {}, "The classes stylesheets name with a dot, between spaces."},
    {"data-cancel", "Button", AttributeKind::Boolean, {}, "Marks the button that goes back; it plays the sound of cancelling."},
    {"data-confirm", "", AttributeKind::Text, {}, "The name of the dialog that asks before this control acts, for the accessibility report."},
    {"data-destructive", "", AttributeKind::Boolean, {}, "Marks a control that deletes something, for the accessibility report."},
    {"data-evidence-kind", "", AttributeKind::OpenWord, kEvidenceKind, "What kind of control the accessibility report calls the element."},
    {"data-hint-action", "", AttributeKind::Text, {}, "The action an input hint stands for, for the accessibility report."},
    {"data-hint-literal", "", AttributeKind::Boolean, {}, "Marks an input hint that is written text and no picture of a key, for the accessibility report."},
    {"data-hold-alternative", "", AttributeKind::Boolean, {}, "Marks a control that can be pressed in place of held, for the accessibility report."},
    {"data-primary", "", AttributeKind::Boolean, {}, "Marks the most important text of the screen, for the accessibility report."},
    {"data-range-unit", "", AttributeKind::Text, {}, "The unit of a slider's or stepper's value, for the accessibility report."},
    {"data-range-wraps", "", AttributeKind::Boolean, {}, "Marks a stepper that starts again after its last value, for the accessibility report."},
    {"decimal-places", "NumberField", AttributeKind::Integer, {}, "How many digits stand after the point, from 0 to 6; 0 without it."},
    {"default-focus", "UI", AttributeKind::Text, {}, "The name of the element that has the focus when the screen opens."},
    {"device-class", kGlyphHolders, AttributeKind::Device, {}, "The device whose pictures are shown; active, which also holds without it, follows the device used last."},
    {"elasticity", kScrollers, AttributeKind::Number, {}, "The seconds the content takes to spring back after an elastic scroll; 0.1 without it."},
    {"empty-text", "Dropdown", AttributeKind::Text, {}, "What the open list says when nothing matches the typed text."},
    {"enabled", "", AttributeKind::Boolean, {}, "false greys the element and what it holds and takes no input."},
    {"filter-text", "Dropdown", AttributeKind::Text, {}, "What the open list's empty search field says."},
    {"focusable", "", AttributeKind::Boolean, {}, "Whether the keyboard and the gamepad can move the focus to the element."},
    {"glyph", kGlyphHolders, AttributeKind::Glyphs, {}, "The picture for every device, such as key/e or pad/south; several stand between spaces."},
    {"glyph-gamepad", kGlyphHolders, AttributeKind::Glyphs, {}, "The picture while the player uses a gamepad."},
    {"glyph-keyboard", kGlyphHolders, AttributeKind::Glyphs, {}, "The picture while the player uses keyboard and mouse."},
    {"glyph-touch", kGlyphHolders, AttributeKind::Glyphs, {}, "The picture while the player uses the touch screen."},
    {"high", kRanges, AttributeKind::Number, {}, "The largest value; 1 for a Slider without it, else 100."},
    {"horizontal-scrollbar", "ScrollView", AttributeKind::Word, kScrollbar, "When the bar at the bottom shows."},
    {"is-delayed", "TextField", AttributeKind::Boolean, {}, "true reports the text when the player is done and not at every key."},
    {"label", "", AttributeKind::Text, {}, "The same as text."},
    {"lang", "", AttributeKind::Text, {}, "The language of the element's text, such as ja or de-CH; without it the document's."},
    {"loc", "", AttributeKind::Term, {}, "The key of the element's text in the localisation tables."},
    {"loc-audio", "", AttributeKind::Term, {}, "The key of a sound in the localisation tables."},
    {"loc-choices", "Dropdown", AttributeKind::Terms, {}, "The keys of the texts to choose from, between commas."},
    {"loc-font", "", AttributeKind::Term, {}, "The key of a font in the localisation tables."},
    {"loc-sprite", "", AttributeKind::Term, {}, "The key of a picture in the localisation tables."},
    {"loc-video", "", AttributeKind::Term, {}, "The key of a video in the localisation tables."},
    {"low", kRanges, AttributeKind::Number, {}, "The smallest value; 0 without it."},
    {"max", kSteppers, AttributeKind::Number, {}, "The largest value of a stepper made of buttons, for the accessibility report."},
    {"max-length", kFields, AttributeKind::Integer, {}, "How many characters the player can type; 0, which also holds without it, sets no end."},
    {"min", kSteppers, AttributeKind::Number, {}, "The smallest value of a stepper made of buttons, for the accessibility report."},
    {"mode", "ScrollView", AttributeKind::Word, kScrollMode, "Which way the content scrolls."},
    {"multiline", "TextField", AttributeKind::Boolean, {}, "true starts a new line when the player presses Enter."},
    {"name", "", AttributeKind::Name, {}, "The name by which C# finds the element and stylesheets name it with #."},
    {"navigation", "Button", AttributeKind::Word, kNavigation, "The button's part in moving through the menu."},
    {"password", "TextField", AttributeKind::Boolean, {}, "true shows a dot for each letter."},
    {"picking", "", AttributeKind::Word, kPicking, "Whether the element takes the pointer. A Label and an InputGlyph let it through without the attribute."},
    {"placeholder", kFields, AttributeKind::Text, {}, "A dim hint while the field is empty, also used by the on-screen keyboard. With this attribute loc translates the hint."},
    {"popup-width", "Dropdown", AttributeKind::Number, {}, "The smallest width of the open list in pixels."},
    {"reveal", "TextField", AttributeKind::Boolean, {}, "true shows the letters of a password field until it loses the focus."},
    {"role", "", AttributeKind::OpenWord, kRole, "What the screen reader calls the element."},
    {"scroll-deceleration-rate", kScrollers, AttributeKind::Number, {}, "The share of its speed the content keeps after one second of gliding, from 0 to 1; 0.135 without it."},
    {"select-all-on-focus", "TextField", AttributeKind::Boolean, {}, "true selects the whole text when the field gets the focus."},
    {"select-all-on-mouse-up", "TextField", AttributeKind::Boolean, {}, "true selects the whole text when the first click into the field ends."},
    {"separator", kGlyphHolders, AttributeKind::Text, {}, "What stands between two pictures; / without it."},
    {"sound-back", "", AttributeKind::Text, {}, "The sound a menu plays when this element goes back."},
    {"sound-change", "", AttributeKind::Text, {}, "The sound a menu plays when this element's value changes."},
    {"sound-click", "", AttributeKind::Text, {}, "The sound a menu plays when this element is pressed."},
    {"sound-confirm", "", AttributeKind::Text, {}, "The same as sound-click, and it wins over it."},
    {"sound-error", "", AttributeKind::Text, {}, "The sound a menu plays when this element refuses."},
    {"sound-move", "", AttributeKind::Text, {}, "The sound a menu plays when the focus moves to this element."},
    {"sound-open", "", AttributeKind::Text, {}, "The sound a menu plays when this element opens a page."},
    {"sound-tick", "", AttributeKind::Text, {}, "The same as sound-change, and it wins over it."},
    {"src", "Image Credits Style", AttributeKind::Asset, {}, "The file: a picture for an Image, a stylesheet for a Style, the list of names for the Credits."},
    {"step", "VisualElement Button Slider", AttributeKind::Number, {}, "How far one press of an arrow key moves a Slider; a twentieth of the range without it."},
    {"style", "", AttributeKind::Style, {}, "Properties for this element alone, written as in a stylesheet: width: 200px; color: white."},
    {"template", "Instance", AttributeKind::Template, {}, "The name of the Template above in the same file whose content is copied here."},
    {"text", "", AttributeKind::Text, {}, "The element's text. Text between its tags does the same."},
    {"tooltip", "", AttributeKind::Text, {}, "The hint that shows while the pointer rests on the element."},
    {"touch-scroll-type", kScrollers, AttributeKind::Word, kTouchScroll, "What a finger does at the end of the content."},
    {"unit", "NumberField", AttributeKind::Text, {}, "The unit that stands beside the number."},
    {"value", kRanges, AttributeKind::Number, {}, "The number the element starts with; 0 without it."},
    {"vertical-scrollbar", "TextField ScrollView", AttributeKind::Word, kScrollbar, "When the bar at the side shows. A TextField without the attribute shows none."},
    {"wheel-step", kScrollers, AttributeKind::Number, {}, "The pixels one notch of the mouse wheel scrolls; 18 without it."},
};
static_assert(std::ranges::is_sorted(kAttributes, {}, &AttributeInfo::name));

bool lists(std::string_view names, std::string_view name) noexcept {
    while (!names.empty()) {
        const std::size_t space = names.find(' ');
        if (names.substr(0, space) == name) return true;
        names = space == std::string_view::npos ? std::string_view() : names.substr(space + 1);
    }
    return false;
}

// ---- properties ---------------------------------------------------------

constexpr WordValue kDisplay[] = {
    {"flex", v(Display::Flex), "The children stand in a row or a column."},
    {"grid", v(Display::Grid), "The children stand in the columns and rows of a grid."},
    {"none", v(Display::None), "The element and what it holds take no room and do not show."},
};
constexpr WordValue kPosition[] = {
    {"relative", v(Position::Relative), "The element stands in its parent's row or column; left, top, right and bottom do nothing."},
    {"absolute", v(Position::Absolute), "The element stands apart from the row, placed by left, top, right and bottom."},
};
constexpr WordValue kAuto[] = {{"auto", 0, "The size follows from the content and the space around."}};
constexpr WordValue kNoLimit[] = {{"none", 0, "No limit."}, {"auto", 0, "No limit."}};
constexpr WordValue kAutoMargin[] = {{"auto", 0, "Takes the free space on that side; on both sides it centres."}};
constexpr WordValue kFlexDirection[] = {
    {"row", v(FlexDirection::Row), "From left to right."},
    {"row-reverse", v(FlexDirection::RowReverse), "From right to left."},
    {"column", v(FlexDirection::Column), "From top to bottom, which also holds without the property."},
    {"column-reverse", v(FlexDirection::ColumnReverse), "From bottom to top."},
};
constexpr WordValue kFlexWrap[] = {
    {"nowrap", v(FlexWrap::NoWrap), "All children stand in one line."},
    {"wrap", v(FlexWrap::Wrap), "Children that do not fit start another line."},
    {"wrap-reverse", v(FlexWrap::WrapReverse), "As wrap, with the lines from the other side."},
};
constexpr WordValue kJustify[] = {
    {"flex-start", v(Justify::FlexStart), "The children stand at the start."},
    {"start", v(Justify::FlexStart), "The same as flex-start."},
    {"flex-end", v(Justify::FlexEnd), "The children stand at the end."},
    {"end", v(Justify::FlexEnd), "The same as flex-end."},
    {"center", v(Justify::Center), "The children stand in the middle."},
    {"space-between", v(Justify::SpaceBetween), "The free space goes between the children."},
    {"space-around", v(Justify::SpaceAround), "Each child has the same free space on both sides."},
    {"space-evenly", v(Justify::SpaceEvenly), "The gaps between the children and at the ends are the same."},
};
constexpr WordValue kAlignItems[] = {
    {"auto", v(Align::Auto), "The same as flex-start. Without the property the children are stretched."},
    {"flex-start", v(Align::FlexStart), "At the start of the line."},
    {"start", v(Align::FlexStart), "The same as flex-start."},
    {"flex-end", v(Align::FlexEnd), "At the end of the line."},
    {"end", v(Align::FlexEnd), "The same as flex-end."},
    {"center", v(Align::Center), "In the middle of the line."},
    {"stretch", v(Align::Stretch), "As large as the line."},
    {"baseline", v(Align::Baseline), "The same as flex-start."},
};
constexpr WordValue kAlignSelf[] = {
    {"auto", v(Align::Auto), "What the parent's property for all its children says."},
    {"flex-start", v(Align::FlexStart), "At the start of the line."},
    {"start", v(Align::FlexStart), "The same as flex-start."},
    {"flex-end", v(Align::FlexEnd), "At the end of the line."},
    {"end", v(Align::FlexEnd), "The same as flex-end."},
    {"center", v(Align::Center), "In the middle of the line."},
    {"stretch", v(Align::Stretch), "As large as the line."},
    {"baseline", v(Align::Baseline), "The same as flex-start."},
};
constexpr WordValue kAlignContent[] = {
    {"flex-start", v(AlignContent::FlexStart), "The lines stand at the start."},
    {"start", v(AlignContent::FlexStart), "The same as flex-start."},
    {"flex-end", v(AlignContent::FlexEnd), "The lines stand at the end."},
    {"end", v(AlignContent::FlexEnd), "The same as flex-end."},
    {"center", v(AlignContent::Center), "The lines stand in the middle."},
    {"stretch", v(AlignContent::Stretch), "The lines share the whole space."},
    {"space-between", v(AlignContent::SpaceBetween), "The free space goes between the lines."},
    {"space-around", v(AlignContent::SpaceAround), "Each line has the same free space on both sides."},
    {"space-evenly", v(AlignContent::SpaceEvenly), "The gaps between the lines and at the ends are the same."},
};
constexpr WordValue kFlex[] = {
    {"none", 0, "The element neither grows nor shrinks."},
    {"auto", 0, "The element grows and shrinks from the size of its content."},
};
constexpr WordValue kNoPicture[] = {{"none", 0, "No picture."}};
constexpr WordValue kSliceRepeat[] = {
    {"stretch", v(SliceRepeat::Stretch), "The edges and the middle stretch."},
    {"repeat", v(SliceRepeat::Repeat), "The edges and the middle repeat."},
    {"round", v(SliceRepeat::Round), "They repeat a whole number of times and stretch a little to fit."},
};
constexpr WordValue kTileSize[] = {{"auto", 0, "As large as the element."}};
constexpr WordValue kRepeat[] = {
    {"repeat", 3, "The picture repeats both ways."},
    {"repeat-x", 1, "The picture repeats sideways."},
    {"repeat-y", 2, "The picture repeats downwards."},
    {"no-repeat", 0, "The picture shows once."},
};
constexpr WordValue kScaleMode[] = {
    {"stretch-to-fill", v(ScaleMode::StretchToFill), "The picture fills the element and loses its proportions."},
    {"scale-to-fit", v(ScaleMode::ScaleToFit), "The whole picture shows and keeps its proportions."},
    {"scale-and-crop", v(ScaleMode::ScaleAndCrop), "The picture fills the element, keeps its proportions and loses its edges."},
};
constexpr WordValue kNoTurn[] = {{"none", 0, "No turn."}};
constexpr WordValue kNoMove[] = {{"none", 0, "No shift."}};
constexpr WordValue kNoScale[] = {{"none", 0, "The size as laid out."}};
constexpr WordValue kOverflow[] = {
    {"visible", v(Overflow::Visible), "What does not fit shows outside the element."},
    {"hidden", v(Overflow::Hidden), "What does not fit is cut off."},
    {"scroll", v(Overflow::Scroll), "What does not fit is cut off and scrolls."},
};
constexpr WordValue kVisibility[] = {
    {"visible", v(Visibility::Visible), "The element shows."},
    {"hidden", v(Visibility::Hidden), "The element keeps its room and does not show."},
};
constexpr WordValue kFontStyle[] = {
    {"normal", 0, "Neither bold nor italic."},
    {"italic", 1, "Italic letters."},
    {"bold", 2, "Bold letters."},
    {"bold-and-italic", 3, "Bold and italic letters."},
};
constexpr WordValue kFontWeight[] = {{"normal", 0, "The weight 400."}, {"bold", 1, "The weight 700."}};
constexpr WordValue kLineHeight[] = {
    {"normal", 0, "1.25 times the size of the letters."},
    {"font-metrics", 1, "The spacing the font itself asks for."},
};
constexpr WordValue kTextAlign[] = {
    {"left", v(TextAlign::Left), "The lines start at the left, or at the right in a text read from right to left."},
    {"center", v(TextAlign::Center), "The lines stand in the middle."},
    {"right", v(TextAlign::Right), "The lines end at the right."},
    {"justify", v(TextAlign::Justify), "The lines fill the whole width."},
    {"start", v(TextAlign::Left), "The same as left."},
    {"end", v(TextAlign::Right), "The same as right."},
};
constexpr WordValue kVerticalAlign[] = {
    {"top", v(VerticalAlign::Top), "The text stands at the top."},
    {"middle", v(VerticalAlign::Middle), "The text stands in the middle."},
    {"bottom", v(VerticalAlign::Bottom), "The text stands at the bottom."},
};
constexpr WordValue kWhiteSpace[] = {
    {"normal", v(WhiteSpace::Normal), "Lines break where the width ends."},
    {"nowrap", v(WhiteSpace::NoWrap), "The text stays on one line."},
    {"pre", v(WhiteSpace::Pre), "Spaces and line ends show as written."},
};
constexpr WordValue kTextOverflow[] = {
    {"clip", v(TextOverflow::Clip), "The text ends at the edge."},
    {"ellipsis", v(TextOverflow::Ellipsis), "The text ends in three dots; it needs overflow: hidden and white-space: nowrap."},
};
constexpr WordValue kOverflowWrap[] = {
    {"normal", v(OverflowWrap::Normal), "A long word stays whole."},
    {"anywhere", v(OverflowWrap::Anywhere), "A word that does not fit breaks."},
};
constexpr WordValue kLineBreak[] = {
    {"auto", v(LineBreakMode::Strict), "The same as strict."},
    {"strict", v(LineBreakMode::Strict), "All rules of the script hold."},
    {"normal", v(LineBreakMode::Normal), "The usual rules hold."},
    {"loose", v(LineBreakMode::Loose), "The fewest rules hold, for short lines."},
    {"anywhere", v(LineBreakMode::Anywhere), "A line can break after every character."},
};
constexpr WordValue kDirection[] = {
    {"auto", v(TextDirection::Auto), "The direction of the first letter."},
    {"ltr", v(TextDirection::Ltr), "From left to right."},
    {"rtl", v(TextDirection::Rtl), "From right to left."},
};
constexpr WordValue kNoShadow[] = {{"none", 0, "No shadow."}};
constexpr WordValue kTransition[] = {
    {"none", 0, "Changes show at once."},
    {"linear", v(Easing::Linear), "The same speed from start to end."},
    {"ease", v(Easing::EaseInOut), "The same as ease-in-out."},
    {"ease-in", v(Easing::EaseIn), "Starts slowly."},
    {"ease-out", v(Easing::EaseOut), "Ends slowly."},
    {"ease-in-out", v(Easing::EaseInOut), "Starts and ends slowly, which also holds without a word."},
};
using platform::CursorShape;
constexpr WordValue kCursor[] = {
    {"auto", v(CursorShape::Arrow), "The arrow."},
    {"default", v(CursorShape::Arrow), "The arrow."},
    {"arrow", v(CursorShape::Arrow), "The arrow."},
    {"text", v(CursorShape::Text), "The bar for text."},
    {"vertical-text", v(CursorShape::Text), "The bar for text."},
    {"pointer", v(CursorShape::Hand), "The hand."},
    {"hand", v(CursorShape::Hand), "The hand."},
    {"ew-resize", v(CursorShape::ResizeHorizontal), "Arrows to the left and right."},
    {"col-resize", v(CursorShape::ResizeHorizontal), "Arrows to the left and right."},
    {"e-resize", v(CursorShape::ResizeHorizontal), "Arrows to the left and right."},
    {"w-resize", v(CursorShape::ResizeHorizontal), "Arrows to the left and right."},
    {"resize-horizontal", v(CursorShape::ResizeHorizontal), "Arrows to the left and right."},
    {"ns-resize", v(CursorShape::ResizeVertical), "Arrows up and down."},
    {"row-resize", v(CursorShape::ResizeVertical), "Arrows up and down."},
    {"n-resize", v(CursorShape::ResizeVertical), "Arrows up and down."},
    {"s-resize", v(CursorShape::ResizeVertical), "Arrows up and down."},
    {"resize-vertical", v(CursorShape::ResizeVertical), "Arrows up and down."},
    {"nwse-resize", v(CursorShape::ResizeDiagNWSE), "Arrows from the top left to the bottom right."},
    {"nw-resize", v(CursorShape::ResizeDiagNWSE), "Arrows from the top left to the bottom right."},
    {"se-resize", v(CursorShape::ResizeDiagNWSE), "Arrows from the top left to the bottom right."},
    {"nesw-resize", v(CursorShape::ResizeDiagNESW), "Arrows from the top right to the bottom left."},
    {"ne-resize", v(CursorShape::ResizeDiagNESW), "Arrows from the top right to the bottom left."},
    {"sw-resize", v(CursorShape::ResizeDiagNESW), "Arrows from the top right to the bottom left."},
    {"move", v(CursorShape::Move), "The cross for moving."},
    {"all-scroll", v(CursorShape::Move), "The cross for moving."},
    {"grab", v(CursorShape::Move), "The cross for moving."},
    {"grabbing", v(CursorShape::Move), "The cross for moving."},
    {"not-allowed", v(CursorShape::NotAllowed), "The sign that nothing can be done here."},
    {"no-drop", v(CursorShape::NotAllowed), "The sign that nothing can be done here."},
    {"crosshair", v(CursorShape::Crosshair), "Fine crossed lines."},
    {"cell", v(CursorShape::Crosshair), "Fine crossed lines."},
    {"pen", v(CursorShape::Pen), "A pen."},
    {"pin", v(CursorShape::Pin), "A pin."},
};
constexpr WordValue kNoSound[] = {{"none", 0, "No sound."}};
constexpr WordValue kSoundBus[] = {{"default", 0, "The bus interface."}, {"none", 0, "The bus interface."}};
constexpr WordValue kRatio[] = {{"auto", 0, "The width and the height are free."}};
constexpr WordValue kGap[] = {{"normal", 0, "No gap."}};
constexpr WordValue kZIndex[] = {{"auto", 0, "The order in the file decides."}};
constexpr WordValue kTracks[] = {
    {"none", 0, "No columns or rows of a given size."},
    {"auto", 0, "As large as the content."},
    {"min-content", 0, "As small as the content allows."},
    {"max-content", 0, "As large as the content without a line break."},
};
constexpr WordValue kGridFlow[] = {
    {"row", v(GridAutoFlow::Row), "The children fill one row after the other."},
    {"column", v(GridAutoFlow::Column), "The children fill one column after the other."},
    {"dense", v(GridAutoFlow::RowDense), "Later children fill gaps that earlier ones left."},
};
constexpr WordValue kGridLine[] = {
    {"auto", 0, "The next free place."},
    {"span", 0, "Followed by how many columns or rows the element covers."},
};

constexpr std::string_view kLengthSyntax = "<length> | <percentage> | auto";
constexpr std::string_view kSpaceSyntax = "<length> | <percentage>";
constexpr std::string_view kColorSyntax = "<color>";
constexpr std::string_view kSoundSyntax = "none | <string>";
constexpr std::string_view kAlignSyntax = "auto | flex-start | start | flex-end | end | center | stretch | baseline";
constexpr std::string_view kAutoTracks = "[ <length> | <percentage> | <number>fr | auto | min-content | max-content | minmax() ]+";
constexpr std::string_view kTemplateTracks = "none | [ <length> | <percentage> | <number>fr | auto | min-content | max-content | minmax() | repeat() ]+";
constexpr std::string_view kGridLineSyntax = "auto | <integer> | span <integer>?";
constexpr std::string_view kGridSpanSyntax = "[ auto | <integer> | span <integer>? ] [ / [ auto | <integer> | span <integer>? ] ]?";

constexpr PropertyInfo kProperties[] = {
    {PropertyId::Display, "display", false, "flex | grid | none", kDisplay, "How the element places its children, or that it does not show at all."},
    {PropertyId::Position, "position", false, "relative | absolute", kPosition, "Whether the element stands in its parent's row or column or apart from it."},
    {PropertyId::Width, "width", false, kLengthSyntax, kAuto, "The width of the element with its padding and border."},
    {PropertyId::Height, "height", false, kLengthSyntax, kAuto, "The height of the element with its padding and border."},
    {PropertyId::MinWidth, "min-width", false, kLengthSyntax, kAuto, "The smallest width; auto keeps the longest word whole."},
    {PropertyId::MinHeight, "min-height", false, kLengthSyntax, kAuto, "The smallest height; auto keeps the content whole."},
    {PropertyId::MaxWidth, "max-width", false, "none | <length> | <percentage> | auto", kNoLimit, "The largest width."},
    {PropertyId::MaxHeight, "max-height", false, "none | <length> | <percentage> | auto", kNoLimit, "The largest height."},
    {PropertyId::Left, "left", false, kLengthSyntax, kAuto, "The distance from the parent's left edge, for an element with position: absolute."},
    {PropertyId::Top, "top", false, kLengthSyntax, kAuto, "The distance from the parent's top edge, for an element with position: absolute."},
    {PropertyId::Right, "right", false, kLengthSyntax, kAuto, "The distance from the parent's right edge, for an element with position: absolute."},
    {PropertyId::Bottom, "bottom", false, kLengthSyntax, kAuto, "The distance from the parent's bottom edge, for an element with position: absolute."},
    {PropertyId::Margin, "margin", false, "[ <length> | <percentage> | auto ]{1,4}", kAutoMargin, "The space outside the border: top, right, bottom and left."},
    {PropertyId::MarginTop, "margin-top", false, kLengthSyntax, kAutoMargin, "The space above the border."},
    {PropertyId::MarginRight, "margin-right", false, kLengthSyntax, kAutoMargin, "The space to the right of the border."},
    {PropertyId::MarginBottom, "margin-bottom", false, kLengthSyntax, kAutoMargin, "The space below the border."},
    {PropertyId::MarginLeft, "margin-left", false, kLengthSyntax, kAutoMargin, "The space to the left of the border."},
    {PropertyId::Padding, "padding", false, "[ <length> | <percentage> ]{1,4}", {}, "The space between the border and the content: top, right, bottom and left."},
    {PropertyId::PaddingTop, "padding-top", false, kSpaceSyntax, {}, "The space between the top border and the content."},
    {PropertyId::PaddingRight, "padding-right", false, kSpaceSyntax, {}, "The space between the right border and the content."},
    {PropertyId::PaddingBottom, "padding-bottom", false, kSpaceSyntax, {}, "The space between the bottom border and the content."},
    {PropertyId::PaddingLeft, "padding-left", false, kSpaceSyntax, {}, "The space between the left border and the content."},
    {PropertyId::BorderWidth, "border-width", false, "<length>{1,4}", {}, "The thickness of the border: top, right, bottom and left. It shows with a border-color."},
    {PropertyId::BorderTopWidth, "border-top-width", false, "<length>", {}, "The thickness of the top border."},
    {PropertyId::BorderRightWidth, "border-right-width", false, "<length>", {}, "The thickness of the right border."},
    {PropertyId::BorderBottomWidth, "border-bottom-width", false, "<length>", {}, "The thickness of the bottom border."},
    {PropertyId::BorderLeftWidth, "border-left-width", false, "<length>", {}, "The thickness of the left border."},
    {PropertyId::BorderRadius, "border-radius", false, "<length>{1,4}", {}, "How round the corners are: top left, top right, bottom right and bottom left."},
    {PropertyId::BorderTopLeftRadius, "border-top-left-radius", false, "<length>", {}, "How round the top left corner is."},
    {PropertyId::BorderTopRightRadius, "border-top-right-radius", false, "<length>", {}, "How round the top right corner is."},
    {PropertyId::BorderBottomRightRadius, "border-bottom-right-radius", false, "<length>", {}, "How round the bottom right corner is."},
    {PropertyId::BorderBottomLeftRadius, "border-bottom-left-radius", false, "<length>", {}, "How round the bottom left corner is."},
    {PropertyId::FlexDirection, "flex-direction", false, "row | row-reverse | column | column-reverse", kFlexDirection, "Which way the children stand."},
    {PropertyId::FlexWrap, "flex-wrap", false, "nowrap | wrap | wrap-reverse", kFlexWrap, "What happens to children that do not fit in one line."},
    {PropertyId::JustifyContent, "justify-content", false, "flex-start | start | flex-end | end | center | space-between | space-around | space-evenly", kJustify, "Where the children stand along their row or column."},
    {PropertyId::AlignItems, "align-items", false, kAlignSyntax, kAlignItems, "Where the children stand across their row or column."},
    {PropertyId::AlignSelf, "align-self", false, kAlignSyntax, kAlignSelf, "Where this element stands across its parent's row or column."},
    {PropertyId::AlignContent, "align-content", false, "flex-start | start | flex-end | end | center | stretch | space-between | space-around | space-evenly", kAlignContent, "How several lines of children share the space across them."},
    {PropertyId::FlexGrow, "flex-grow", false, "<number>", {}, "The element's share of the free space in its row or column; 0 takes none."},
    {PropertyId::FlexShrink, "flex-shrink", false, "<number>", {}, "The element's share of what is missing when the children do not fit; 0 keeps its size."},
    {PropertyId::FlexBasis, "flex-basis", false, kLengthSyntax, kAuto, "The size along the row or column before growing and shrinking."},
    {PropertyId::Flex, "flex", false, "none | auto | <number> <number>? [ <length> | <percentage> | auto ]?", kFlex, "flex-grow, flex-shrink and flex-basis in one."},
    {PropertyId::BackgroundColor, "background-color", false, kColorSyntax, {}, "The colour behind the content."},
    {PropertyId::BorderColor, "border-color", false, "<color>{1,4}", {}, "The colour of the border: top, right, bottom and left."},
    {PropertyId::BorderTopColor, "border-top-color", false, kColorSyntax, {}, "The colour of the top border."},
    {PropertyId::BorderRightColor, "border-right-color", false, kColorSyntax, {}, "The colour of the right border."},
    {PropertyId::BorderBottomColor, "border-bottom-color", false, kColorSyntax, {}, "The colour of the bottom border."},
    {PropertyId::BorderLeftColor, "border-left-color", false, kColorSyntax, {}, "The colour of the left border."},
    {PropertyId::BackgroundImage, "background-image", false, "none | <url> | linear-gradient() | radial-gradient() | repeating-linear-gradient() | repeating-radial-gradient()", kNoPicture, "The picture or colour gradient behind the content."},
    {PropertyId::BackgroundSlice, "background-slice", false, "<length>{1,4}", {}, "The edges of the picture that keep their size while the middle stretches, in pixels of the picture: top, right, bottom and left."},
    {PropertyId::BackgroundSliceScale, "background-slice-scale", false, "<number>", {}, "How large the edges of background-slice are drawn; 1 is one pixel for each pixel of the picture."},
    {PropertyId::BackgroundSliceRepeat, "background-slice-repeat", false, "[ stretch | repeat | round ]{1,2}", kSliceRepeat, "What the edges and the middle of a sliced picture do: across and down."},
    {PropertyId::BackgroundSize, "background-size", false, "[ auto | <length> ]{1,2}", kTileSize, "The width and height of one tile of the picture."},
    {PropertyId::BackgroundRepeat, "background-repeat", false, "repeat | repeat-x | repeat-y | no-repeat", kRepeat, "Whether the picture repeats."},
    {PropertyId::BackgroundScale, "background-scale", false, "stretch-to-fill | scale-to-fit | scale-and-crop", kScaleMode, "How the picture fits into the element."},
    {PropertyId::Tint, "tint", false, kColorSyntax, {}, "A colour the picture is multiplied by; white leaves it as it is."},
    {PropertyId::Opacity, "opacity", false, "<number>", {}, "How solid the element and what it holds are, from 0 to 1."},
    {PropertyId::Rotate, "rotate", false, "none | <angle>", kNoTurn, "The turn clockwise about transform-origin: 90deg, 1rad, 0.5turn or 100grad."},
    {PropertyId::Translate, "translate", false, "none | [ <length> | <percentage> ]{1,2}", kNoMove, "The shift to the right and downwards after the layout; a percentage is of the element's own size."},
    {PropertyId::Scale, "scale", false, "none | [ <number> | <percentage> ]{1,3}", kNoScale, "The size after the layout about transform-origin: one factor, or one across and one down."},
    {PropertyId::TransformOrigin, "transform-origin", false, "[ <length> | <percentage> ]{1,2}", {}, "The point rotate and scale turn about, from the top left; the middle without the property."},
    {PropertyId::TooltipDelay, "tooltip-delay", false, "<time>", {}, "How long the pointer rests before the tooltip shows, such as 500ms or 0.5s."},
    {PropertyId::Overflow, "overflow", false, "visible | hidden | scroll", kOverflow, "What happens to content that does not fit."},
    {PropertyId::Visibility, "visibility", true, "visible | hidden", kVisibility, "Whether the element shows; it keeps its room."},
    {PropertyId::Color, "color", true, kColorSyntax, {}, "The colour of the text.", true},
    {PropertyId::FontSize, "font-size", true, "<length>", {}, "The size of the letters.", true},
    {PropertyId::FontFamily, "font-family", true, "<string>", {}, "The font: a font file of the project or the name of a font family.", true},
    {PropertyId::FontStyle, "font-style", true, "normal | italic | bold | bold-and-italic", kFontStyle, "Italic or bold letters."},
    {PropertyId::FontWeight, "font-weight", true, "normal | bold | <number>", kFontWeight, "The weight of the letters, from 1 to 1000."},
    {PropertyId::LineHeight, "line-height", true, "normal | font-metrics | <length>", kLineHeight, "The distance from one line of text to the next in pixels.", true},
    {PropertyId::LetterSpacing, "letter-spacing", true, "<length>", {}, "The extra space between two letters."},
    {PropertyId::TextAlign, "text-align", true, "left | center | right | justify | start | end", kTextAlign, "Where the lines of text stand from side to side.", true},
    {PropertyId::VerticalAlign, "vertical-align", true, "top | middle | bottom", kVerticalAlign, "Where the text stands from top to bottom.", true},
    {PropertyId::WhiteSpace, "white-space", true, "normal | nowrap | pre", kWhiteSpace, "Whether the text breaks into lines."},
    {PropertyId::TextOverflow, "text-overflow", false, "clip | ellipsis", kTextOverflow, "How a line that does not fit ends."},
    {PropertyId::OverflowWrap, "overflow-wrap", true, "normal | anywhere", kOverflowWrap, "What happens to a word wider than the line."},
    {PropertyId::LineBreak, "line-break", true, "auto | strict | normal | loose | anywhere", kLineBreak, "How strictly the line breaks of Chinese and Japanese are chosen."},
    {PropertyId::Lang, "lang", true, "<string>", {}, "The language of the text, such as ja or de-CH."},
    {PropertyId::Direction, "direction", true, "auto | ltr | rtl", kDirection, "Which way the text runs."},
    {PropertyId::TextShadow, "text-shadow", true, "none | <length>{2} <color>?", kNoShadow, "A shadow under the text: how far right, how far down and its colour."},
    {PropertyId::TextOutline, "text-outline", true, "<length> <color>?", {}, "A line around the letters: its thickness and colour."},
    {PropertyId::TextOutlineColor, "text-outline-color", true, kColorSyntax, {}, "The colour of the line around the letters."},
    {PropertyId::PasswordMask, "password-mask", false, "<string>", {}, "The one character a password field shows for each letter."},
    {PropertyId::Transition, "transition", false, "none | [ <string> <time> <time>? [ linear | ease | ease-in | ease-out | ease-in-out ]? ]#", kTransition, "How a property moves to a new value: its name, the time, a delay and the course. Commas separate several."},
    {PropertyId::Cursor, "cursor", true, "auto | default | text | pointer | move | crosshair | not-allowed | ew-resize | ns-resize | nesw-resize | nwse-resize", kCursor, "The shape of the mouse pointer over the element."},
    {PropertyId::SoundFocus, "sound-focus", true, kSoundSyntax, kNoSound, "The sound when the focus moves to the element: a sound file or a sound group.", true},
    {PropertyId::SoundPress, "sound-press", true, kSoundSyntax, kNoSound, "The sound when a press on the element begins.", true},
    {PropertyId::SoundConfirm, "sound-confirm", true, kSoundSyntax, kNoSound, "The sound when the element is pressed.", true},
    {PropertyId::SoundCancel, "sound-cancel", true, kSoundSyntax, kNoSound, "The sound when the player goes back.", true},
    {PropertyId::SoundBus, "sound-bus", true, "default | <string>", kSoundBus, "The bus of the mixer the element's sounds play on.", true},
    {PropertyId::AspectRatio, "aspect-ratio", false, "auto | <number> [ / <number> ]?", kRatio, "The width divided by the height, such as 16 / 9; it sets the side that has no size of its own."},
    {PropertyId::Gap, "gap", false, "[ normal | <length> | <percentage> ]{1,2}", kGap, "The space between rows and between columns of children."},
    {PropertyId::RowGap, "row-gap", false, "normal | <length> | <percentage>", kGap, "The space between rows of children."},
    {PropertyId::ColumnGap, "column-gap", false, "normal | <length> | <percentage>", kGap, "The space between columns of children."},
    {PropertyId::ZIndex, "z-index", false, "auto | <integer>", kZIndex, "Which of the parent's children lies on top; a higher number is nearer."},
    {PropertyId::BoxShadow, "box-shadow", false, "none | [ inset? && <length>{2,4} && <color>? ]#", kNoShadow, "A shadow around the element: how far right, how far down, how soft, how much larger and its colour. inset draws it inside."},
    {PropertyId::GridTemplateColumns, "grid-template-columns", false, kTemplateTracks, kTracks, "The widths of the grid's columns; 1fr is a share of the free space."},
    {PropertyId::GridTemplateRows, "grid-template-rows", false, kTemplateTracks, kTracks, "The heights of the grid's rows; 1fr is a share of the free space."},
    {PropertyId::GridAutoColumns, "grid-auto-columns", false, kAutoTracks, std::span<const WordValue>(kTracks).subspan(1), "The widths of columns that grid-template-columns does not name."},
    {PropertyId::GridAutoRows, "grid-auto-rows", false, kAutoTracks, std::span<const WordValue>(kTracks).subspan(1), "The heights of rows that grid-template-rows does not name."},
    {PropertyId::GridAutoFlow, "grid-auto-flow", false, "[ row | column ] || dense", kGridFlow, "In which order the children fill the grid."},
    {PropertyId::GridColumn, "grid-column", false, kGridSpanSyntax, kGridLine, "The columns the element covers: the first line and the last."},
    {PropertyId::GridColumnStart, "grid-column-start", false, kGridLineSyntax, kGridLine, "The line of the grid at the element's left edge."},
    {PropertyId::GridColumnEnd, "grid-column-end", false, kGridLineSyntax, kGridLine, "The line of the grid at the element's right edge."},
    {PropertyId::GridRow, "grid-row", false, kGridSpanSyntax, kGridLine, "The rows the element covers: the first line and the last."},
    {PropertyId::GridRowStart, "grid-row-start", false, kGridLineSyntax, kGridLine, "The line of the grid at the element's top edge."},
    {PropertyId::GridRowEnd, "grid-row-end", false, kGridLineSyntax, kGridLine, "The line of the grid at the element's bottom edge."},
    {PropertyId::JustifyItems, "justify-items", false, kAlignSyntax, kAlignItems, "Where the children stand from side to side in their cells of the grid."},
    {PropertyId::JustifySelf, "justify-self", false, kAlignSyntax, kAlignSelf, "Where this element stands from side to side in its cell of the grid."},
};
constexpr std::size_t kPropertyCount = static_cast<std::size_t>(PropertyId::JustifySelf);
static_assert(std::size(kProperties) == kPropertyCount);
static_assert([] {
    for (std::size_t i = 0; i < std::size(kProperties); ++i) if (static_cast<std::size_t>(kProperties[i].id) != i + 1) return false;
    return true;
}(), "a row of kProperties stands at its PropertyId");

// a second name that parse_property_id takes and no list offers
struct PropertyAlias { std::string_view name; PropertyId id; };
constexpr PropertyAlias kAliases[] = {{"-unity-font-style", PropertyId::FontStyle}};

struct HashedName { std::uint64_t hash = 0; std::string_view name; PropertyId id = PropertyId::Unknown; };
constexpr auto kByHash = [] {
    std::array<HashedName, std::size(kProperties) + std::size(kAliases)> out{};
    std::size_t n = 0;
    for (const PropertyInfo& p : kProperties) out[n++] = HashedName{core::fnv1a64(p.name), p.name, p.id};
    for (const PropertyAlias& a : kAliases) out[n++] = HashedName{core::fnv1a64(a.name), a.name, a.id};
    std::ranges::sort(out, {}, &HashedName::hash);
    return out;
}();
static_assert(std::ranges::adjacent_find(kByHash, {}, &HashedName::hash) == kByHash.end(), "two names of a property hash alike or stand twice");

constexpr ColorName kColors[] = {
    {"black", 0x000000}, {"white", 0xFFFFFF}, {"red", 0xFF0000}, {"green", 0x008000}, {"blue", 0x0000FF}, {"yellow", 0xFFFF00},
    {"cyan", 0x00FFFF}, {"magenta", 0xFF00FF}, {"gray", 0x808080}, {"grey", 0x808080}, {"silver", 0xC0C0C0}, {"orange", 0xFFA500},
    {"purple", 0x800080}, {"lime", 0x00FF00}, {"navy", 0x000080}, {"teal", 0x008080}, {"maroon", 0x800000}, {"olive", 0x808000},
};

constexpr WordValue kPseudos[] = {
    {"hover", v(Pseudo::Hover), "While the pointer is over the element or something in it."},
    {"active", v(Pseudo::Active), "While the element is pressed."},
    {"focus", v(Pseudo::Focus), "While the element has the focus of the keyboard or gamepad."},
    {"disabled", v(Pseudo::Disabled), "While the element or one around it takes no input."},
    {"checked", v(Pseudo::Checked), "While a Toggle is on."},
    {"root", v(Pseudo::Root), "The document itself; variables such as --accent stand here."},
    {"enabled", v(Pseudo::Enabled), "While the element takes input."},
    {"selected", v(Pseudo::Selected), "The selected row of a list or choice of a Dropdown."},
};
static_assert([] {
    for (std::size_t i = 0; i < std::size(kPseudos); ++i) if (kPseudos[i].value != 1u << i) return false;
    return std::size(kPseudos) == 8;
}(), "a row of kPseudos stands at its bit");

constexpr MediaFeatureInfo kMediaFeatures[] = {
    {"profile", "desktop, handheld, console or a profile of the game", "The kind of device the game runs on."},
    {"platform", "macos, windows, linux, android, ios or web", "The system the game runs on."},
    {"size", "compact, medium or expanded", "The width of the document: compact below 600, medium below 1200."},
    {"locale", "a language such as de or de-CH", "The language the game shows."},
    {"dir", "ltr or rtl", "Which way the language is written."},
    {"direction", "ltr or rtl", "The same as dir."},
    {"min-width", "a length", "The document is at least this wide."},
    {"max-width", "a length", "The document is at most this wide."},
    {"min-height", "a length", "The document is at least this high."},
    {"max-height", "a length", "The document is at most this high."},
    {"safe-area", "none, inset, top, right, bottom or left", "Whether a notch or a rounded corner takes room at an edge."},
};

bool whole_number(std::string_view text) noexcept {
    std::int64_t n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    return !text.empty() && ec == std::errc() && end == text.data() + text.size();
}

}  // namespace

std::span<const AttributeInfo> attributes() noexcept { return kAttributes; }

bool attribute_applies(const AttributeInfo& attribute, std::string_view element) noexcept {
    if (attribute.elements.empty()) return element != "UI" && element != "Style";
    return lists(attribute.elements, element);
}

const AttributeInfo* attribute_info(std::string_view element, std::string_view name) noexcept {
    const AttributeInfo* it = std::ranges::lower_bound(kAttributes, name, {}, &AttributeInfo::name);
    return it != std::end(kAttributes) && it->name == name && attribute_applies(*it, element) ? it : nullptr;
}

std::vector<WordValue> attribute_words(const AttributeInfo& attribute) {
    std::vector<WordValue> out(attribute.words.begin(), attribute.words.end());
    if (attribute.kind == AttributeKind::Boolean) return {{"true", 1, "Yes."}, {"false", 0, "No."}};
    if (attribute.kind == AttributeKind::Device) {
        out.push_back({"active", 0, "The device the player used last."});
        for (std::uint8_t i = 1; i < v(platform::DeviceClass::Count); ++i) out.push_back({platform::device_class_name(static_cast<platform::DeviceClass>(i)), i, {}});
    }
    if (attribute.kind == AttributeKind::Glyphs)
        for (std::uint16_t i = 1; i < static_cast<std::uint16_t>(GlyphId::NativeKeyFirst); ++i)
            if (const std::string_view name = glyph_name(static_cast<GlyphId>(i)); !name.empty()) out.push_back({name, 0, {}});
    return out;
}

bool attribute_takes(const AttributeInfo& attribute, std::string_view value, std::string& why) {
    const auto one_of = [&](std::string_view text) {
        const std::vector<WordValue> words = attribute_words(attribute);
        if (std::ranges::find(words, text, &WordValue::name) != words.end()) return true;
        why = "one of";
        for (const WordValue& w : words) why += (w.name == words.front().name ? " " : ", ") + std::string(w.name);
        return false;
    };
    switch (attribute.kind) {
        case AttributeKind::Boolean:
        case AttributeKind::Word: return one_of(value);
        case AttributeKind::Device: return value.empty() || one_of(value);
        case AttributeKind::Number: {
            double read = 0;
            if (core::json::read_number(value, read)) return true;
            why = "a number";
            return false;
        }
        case AttributeKind::Integer:
            if (whole_number(value)) return true;
            why = "a whole number";
            return false;
        case AttributeKind::Name:
            if (value.find('.') == std::string_view::npos) return true;
            why = "a name without a '.', because a stylesheet and Find read a class after it";
            return false;
        case AttributeKind::Glyphs:
            for (std::size_t at = 0; at < value.size();) {
                const std::size_t end = std::min(value.find_first_of(" \t", at), value.size());
                if (end > at && glyph_named(value.substr(at, end - at)) == GlyphId::None) {
                    why = "names of keys and buttons, such as key/e, mouse/left or pad/south";
                    return false;
                }
                at = end + 1;
            }
            return true;
        case AttributeKind::Text:
        case AttributeKind::Classes:
        case AttributeKind::Style:
        case AttributeKind::OpenWord:
        case AttributeKind::Asset:
        case AttributeKind::Term:
        case AttributeKind::Terms:
        case AttributeKind::Binding:
        case AttributeKind::Template: return true;
    }
    return true;
}

std::span<const WordValue> picking_words() noexcept { return kPicking; }
std::span<const WordValue> scroll_mode_words() noexcept { return kScrollMode; }
std::span<const WordValue> scrollbar_words() noexcept { return kScrollbar; }
std::span<const WordValue> touch_scroll_words() noexcept { return kTouchScroll; }
std::span<const WordValue> navigation_words() noexcept { return kNavigation; }
std::uint8_t word_value(std::span<const WordValue> words, std::string_view text, std::uint8_t otherwise) noexcept {
    for (const WordValue& w : words) if (w.name == text) return w.value;
    return otherwise;
}

std::span<const PropertyInfo> properties() noexcept { return kProperties; }
const PropertyInfo* property_info(PropertyId id) noexcept { return id == PropertyId::Unknown ? nullptr : &kProperties[static_cast<std::size_t>(id) - 1]; }
const PropertyInfo* property_info(std::string_view name) noexcept { return property_info(parse_property_id(name)); }

PropertyId parse_property_id(std::string_view name) noexcept {
    const std::uint64_t hash = core::fnv1a64(name);
    const auto it = std::ranges::lower_bound(kByHash, hash, {}, &HashedName::hash);
    return it != kByHash.end() && it->hash == hash && it->name == name ? it->id : PropertyId::Unknown;
}
bool property_inherits(std::string_view name) noexcept {
    const PropertyInfo* p = property_info(name);
    return p != nullptr && p->inherits;
}
std::vector<std::string_view> known_properties() {
    std::vector<std::string_view> out;
    out.reserve(std::size(kProperties));
    for (const PropertyInfo& p : kProperties) out.push_back(p.name);
    return out;
}

std::span<const ColorName> color_names() noexcept { return kColors; }
std::span<const WordValue> pseudo_classes() noexcept { return kPseudos; }
std::span<const MediaFeatureInfo> media_features() noexcept { return kMediaFeatures; }

}  // namespace jage::ui
