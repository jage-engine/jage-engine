# UI controls

| Type | Focusable | Intrinsic leaf | Default picking |
|---|---|---|---|
| VisualElement | no | no | position |
| Label | no | yes | ignore |
| Button | yes | no | position |
| Image | no | yes | position |
| TextField | yes | yes | position |
| NumberField | yes | yes | position |
| Toggle | yes | no | position |
| Slider | yes | no | position |
| ScrollView | no | no | position |
| ListView | yes | no | position |
| Dropdown | yes | no | position |
| ProgressBar | no | no | position |
| Template | no | no | position |
| Instance | no | no | position |
| Canvas | no | no | position |
| InputGlyph | no | yes | ignore |
| InputPrompt | no | no | position |
| Credits | no | no | position |

## Pointer rules

- **Default picking:** Every control defaults to `position` (`Element::picking() == true`, C# `Picking.Position`) except `Label` and `InputGlyph`, which default to `ignore` (`Picking.Ignore`) so pointer events pass through decorative text and glyphs to an enclosing row or button.
- **Handler auto-picking and explicit choice:** Registering a bubble-phase pointer handler (`OnClick`, `OnPointerEnter`, `OnPointerLeave`, `OnPointerDown`, `OnPointerUp`, `OnPointerMove`, `OnWheel`, `Button.Clicked`, `ui_element_listen` pointer kinds, C++ `Element::set_pointer_listened`) turns picking on unless picking was set explicitly (`picking` attribute, `Element::set_picking`, C# `Element.Picking`). A pointer handler on an element with picking explicitly set to `ignore` emits one warning per element.
- **Hover state vs enter/leave events:** `:hover` (`Pseudo::Hover`, C# `Element.IsHovered`) applies to the hit element and every ancestor up to the root, updating only the net difference when the hit moves. `Element::on_hover` and C# `OnPointerEnter` / `OnPointerLeave` (`JAGE_UI_ENTER`, `JAGE_UI_LEAVE`) fire on the single hit element only (leaving the previous hit element and entering the new hit element) and do not trickle down or bubble. Moving from a container onto a pickable child leaves the container and enters only the child while both keep `:hover`.
- **Click and pointer propagation:** Pointer down, up, move, wheel and cancel trickle down from root to target and bubble from target to root. A left press selects the hit element or nearest clickable or focusable ancestor (`on_click`, `Button`, `Toggle`, list item, dropdown item, or focusable control) and clicks it on release inside that target; clicking a default `Label` without its own pointer handler therefore clicks its parent row or button.

## NumberField

`<NumberField name="width" value="100" low="1" high="1000" decimal-places="1" unit="mm"/>`

| Attribute | Default | Contract |
|---|---|---|
| value | 0 | Numeric value, rounded to the decimal grid and clamped on update |
| low / high | 0 / 100 | Inclusive bounds within -1000000000 to 1000000000 |
| decimal-places | 0 | Integer from 0 through 6; zero removes the decimal key |
| unit | empty | Text beside the number and in the pad readout |
| bind | empty | Two-way numeric data path |

C++: `make_element("NumberField")`, `set_attribute`, `set_value`, `value`, `text`, `on_change`, `on_confirm`.
C#: `Jage.UI.NumberField`, `LowValue`, `HighValue`, `DecimalPlaces`, `Unit`, `Value`, `Text`, `SetValueWithoutNotify`, `OnValueChanged`, `OnConfirmed`, `OffConfirmed`.
The ABI delivers `JAGE_UI_CHANGE` and `JAGE_UI_CONFIRM` with `JageUiEvent.value`.
The document observer receives `change`, `confirm`, `open` and `cancel`. A confirm is explicit; cancellation restores the opening value and sends a change when that value differs.

Focus or a click opens a root overlay of buttons. Digits, decimal point, backspace, confirm and cancel use the text field's caret editing path. A negative range adds a sign key. Typed text enters digits, a point or comma and `-` (the sign); the digit, keypad, point and minus keys count only in a frame without text, as on Android. Backspace, Delete, Enter and Escape use the existing document input contract. No system keyboard is requested.
A prefix toward zero can be incomplete while entering a minimum such as 10; only an in-range draft updates the numeric value or enables confirm. Overflow, extra decimal places, exponent notation and non-numeric text are refused. Cancel, Tab, focus loss, pointer cancellation and subtree release restore the opening value. Invalid bounds or precision prevent opening.

The default skin uses `--jage-ui-touch-height`, `--jage-ui-space`, `--jage-ui-bg`, `--jage-ui-panel`, `--jage-ui-text`, `--jage-ui-border`, `--jage-ui-radius` and the button state tokens. Classes: `jage-number-pad`, `jage-number-pad__row`, `jage-number-pad__key`, `jage-number-pad__value`, and `jage-number-pad--compact` while the panel is lower than the pad, which then takes the panel's height with its rows sharing it. The pad opens with the value selected (`jage-number-field--selected`, `jage-number-pad__value--selected`): the first digit or point replaces it, Backspace edits it. A refused input marks the readout `jage-number-pad__value--refused` (`--jage-ui-error`) for 0.6 s and sends `refuse`.
`jage ui types`, `jage ui layout` and their CLI MCP twin inspect the control; the layout dump includes its numeric settings and draft.
