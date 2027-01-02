# UI elements, attributes and properties

What a markup file and a stylesheet can say. The schema and the data in `cache/code/ui` that code editors read, and `jage ui check`, come from the same tables.

## Elements

| Element | What it is | Focusable | Holds elements | Default picking |
|---|---|---|---|---|
| VisualElement | A box that holds other elements. | no | yes | position |
| Label | A text. | no | no | ignore |
| Button | A button with a text, a picture or both. | yes | yes | position |
| Image | A picture. | no | no | position |
| TextField | A field the player types text into. | yes | no | position |
| NumberField | A field for a number, with keys for the digits on the screen. | yes | no | position |
| Toggle | A check box with a text. | yes | yes | position |
| Slider | A handle the player drags between two numbers. | yes | yes | position |
| ScrollView | A view that scrolls what does not fit into it. | no | yes | position |
| ListView | Rows made from a list in the document's data, one of them selected. | yes | yes | position |
| Dropdown | A button that opens a list to choose from. | yes | yes | position |
| ProgressBar | A bar that fills up to a value. | no | yes | position |
| Template | A part of the page to use several times. It does not show itself; an Instance below it does. | no | yes | position |
| Instance | A copy of the Template it names. | no | yes | position |
| Canvas | An area that C# draws into. | no | yes | position |
| InputGlyph | The picture of a key or button of the device the player uses. | no | no | ignore |
| InputPrompt | The picture of an action's key or button with a text beside it. | no | yes | position |
| Credits | The game's credits, made from its list of names. | no | yes | position |

## Attributes

An attribute whose name begins with `data-` is free: C# reads it with `GetAttribute`.

| Attribute | Elements | Takes | What it does |
|---|---|---|---|
| `action` | InputPrompt | text | The input action whose key or button the prompt shows. |
| `alt` | every | text | What a screen reader says in place of the element's text; a key of the localisation tables is translated. |
| `aria-label` | every | text | The element's name in the accessibility report of jage ui evidence. |
| `bind` | every | a path into the document's data | The path of the value in the document's data that the element shows, and changes where the player can. |
| `bind-loc` | every | a path into the document's data | The path of a localisation key in the document's data; the text follows the language. |
| `bind-loc-audio` | every | a path into the document's data | The path of the localisation key of a sound in the document's data. |
| `bind-loc-font` | every | a path into the document's data | The path of the localisation key of a font in the document's data. |
| `bind-loc-sprite` | every | a path into the document's data | The path of the localisation key of a picture in the document's data. |
| `bind-loc-video` | every | a path into the document's data | The path of the localisation key of a video in the document's data. |
| `bind-selected` | ListView | a path into the document's data | The path in the document's data that holds the number of the selected row. |
| `checked` | every | `true`, `false` | Whether a Toggle is on. Any other element takes the state :checked with it. |
| `choices` | Dropdown | text | The texts to choose from between commas; a comma inside a text is written as \,. |
| `class` | every | names of classes between spaces | The classes stylesheets name with a dot, between spaces. |
| `data-cancel` | Button | `true`, `false` | Marks the button that goes back; it plays the sound of cancelling. |
| `data-confirm` | every | text | The name of the dialog that asks before this control acts, for the accessibility report. |
| `data-destructive` | every | `true`, `false` | Marks a control that deletes something, for the accessibility report. |
| `data-evidence-kind` | every | `button`, `toggle`, `slider`, `stepper`, `cycle`, `dropdown`, `text-field`, `tab` or another text | What kind of control the accessibility report calls the element. |
| `data-hint-action` | every | text | The action an input hint stands for, for the accessibility report. |
| `data-hint-literal` | every | `true`, `false` | Marks an input hint that is written text and no picture of a key, for the accessibility report. |
| `data-hold-alternative` | every | `true`, `false` | Marks a control that can be pressed in place of held, for the accessibility report. |
| `data-primary` | every | `true`, `false` | Marks the most important text of the screen, for the accessibility report. |
| `data-range-unit` | every | text | The unit of a slider's or stepper's value, for the accessibility report. |
| `data-range-wraps` | every | `true`, `false` | Marks a stepper that starts again after its last value, for the accessibility report. |
| `decimal-places` | NumberField | a whole number | How many digits stand after the point, from 0 to 6; 0 without it. |
| `default-focus` | UI | text | The name of the element that has the focus when the screen opens. |
| `device-class` | InputGlyph, InputPrompt | `active`, `keyboard-mouse`, `touch`, `gamepad-generic`, `gamepad-letters`, `gamepad-shapes`, `gamepad-mirrored`, `handheld`, `platform` | The device whose pictures are shown; active, which also holds without it, follows the device used last. |
| `elasticity` | VisualElement, TextField, ScrollView, ListView | a number | The seconds the content takes to spring back after an elastic scroll; 0.1 without it. |
| `empty-text` | Dropdown | text | What the open list says when nothing matches the typed text. |
| `enabled` | every | `true`, `false` | false greys the element and what it holds and takes no input. |
| `filter-text` | Dropdown | text | What the open list's empty search field says. |
| `focusable` | every | `true`, `false` | Whether the keyboard and the gamepad can move the focus to the element. |
| `glyph` | InputGlyph, InputPrompt | names of keys and buttons between spaces, such as `key/e` or `pad/south` | The picture for every device, such as key/e or pad/south; several stand between spaces. |
| `glyph-gamepad` | InputGlyph, InputPrompt | names of keys and buttons between spaces, such as `key/e` or `pad/south` | The picture while the player uses a gamepad. |
| `glyph-keyboard` | InputGlyph, InputPrompt | names of keys and buttons between spaces, such as `key/e` or `pad/south` | The picture while the player uses keyboard and mouse. |
| `glyph-touch` | InputGlyph, InputPrompt | names of keys and buttons between spaces, such as `key/e` or `pad/south` | The picture while the player uses the touch screen. |
| `high` | NumberField, Slider, ProgressBar | a number | The largest value; 1 for a Slider without it, else 100. |
| `horizontal-scrollbar` | ScrollView | `auto`, `always`, `hidden` | When the bar at the bottom shows. |
| `is-delayed` | TextField | `true`, `false` | true reports the text when the player is done and not at every key. |
| `label` | every | text | The same as text. |
| `lang` | every | text | The language of the element's text, such as ja or de-CH; without it the document's. |
| `loc` | every | a key of the localisation tables | The key of the element's text in the localisation tables. |
| `loc-audio` | every | a key of the localisation tables | The key of a sound in the localisation tables. |
| `loc-choices` | Dropdown | keys of the localisation tables between commas | The keys of the texts to choose from, between commas. |
| `loc-font` | every | a key of the localisation tables | The key of a font in the localisation tables. |
| `loc-sprite` | every | a key of the localisation tables | The key of a picture in the localisation tables. |
| `loc-video` | every | a key of the localisation tables | The key of a video in the localisation tables. |
| `low` | NumberField, Slider, ProgressBar | a number | The smallest value; 0 without it. |
| `max` | VisualElement, Button | a number | The largest value of a stepper made of buttons, for the accessibility report. |
| `max-length` | TextField, NumberField | a whole number | How many characters the player can type; 0, which also holds without it, sets no end. |
| `min` | VisualElement, Button | a number | The smallest value of a stepper made of buttons, for the accessibility report. |
| `mode` | ScrollView | `vertical`, `horizontal`, `both` | Which way the content scrolls. |
| `multiline` | TextField | `true`, `false` | true starts a new line when the player presses Enter. |
| `name` | every | a name without a `.` | The name by which C# finds the element and stylesheets name it with #. |
| `navigation` | Button | `back`, `tab` | The button's part in moving through the menu. |
| `password` | TextField | `true`, `false` | true shows a dot for each letter. |
| `picking` | every | `position`, `ignore`, `true`, `false` | Whether the element takes the pointer. A Label and an InputGlyph let it through without the attribute. |
| `placeholder` | TextField, NumberField | text | A dim hint while the field is empty, also used by the on-screen keyboard. With this attribute loc translates the hint. |
| `popup-width` | Dropdown | a number | The smallest width of the open list in pixels. |
| `reveal` | TextField | `true`, `false` | true shows the letters of a password field until it loses the focus. |
| `role` | every | `heading`, `text`, `notice`, `button`, `tab`, `toggle`, `slider`, `choice`, `field`, `binding`, `image`, `document`, `presentation` or another text | What the screen reader calls the element. |
| `scroll-deceleration-rate` | VisualElement, TextField, ScrollView, ListView | a number | The share of its speed the content keeps after one second of gliding, from 0 to 1; 0.135 without it. |
| `select-all-on-focus` | TextField | `true`, `false` | true selects the whole text when the field gets the focus. |
| `select-all-on-mouse-up` | TextField | `true`, `false` | true selects the whole text when the first click into the field ends. |
| `separator` | InputGlyph, InputPrompt | text | What stands between two pictures; / without it. |
| `sound-back` | every | text | The sound a menu plays when this element goes back. |
| `sound-change` | every | text | The sound a menu plays when this element's value changes. |
| `sound-click` | every | text | The sound a menu plays when this element is pressed. |
| `sound-confirm` | every | text | The same as sound-click, and it wins over it. |
| `sound-error` | every | text | The sound a menu plays when this element refuses. |
| `sound-move` | every | text | The sound a menu plays when the focus moves to this element. |
| `sound-open` | every | text | The sound a menu plays when this element opens a page. |
| `sound-tick` | every | text | The same as sound-change, and it wins over it. |
| `src` | Image, Credits, Style | a file | The file: a picture for an Image, a stylesheet for a Style, the list of names for the Credits. |
| `step` | VisualElement, Button, Slider | a number | How far one press of an arrow key moves a Slider; a twentieth of the range without it. |
| `style` | every | declarations as in a stylesheet | Properties for this element alone, written as in a stylesheet: width: 200px; color: white. |
| `template` | Instance | the name of a Template | The name of the Template above in the same file whose content is copied here. |
| `text` | every | text | The element's text. Text between its tags does the same. |
| `tooltip` | every | text | The hint that shows while the pointer rests on the element. |
| `touch-scroll-type` | VisualElement, TextField, ScrollView, ListView | `clamped`, `elastic`, `unrestricted` | What a finger does at the end of the content. |
| `unit` | NumberField | text | The unit that stands beside the number. |
| `value` | NumberField, Slider, ProgressBar | a number | The number the element starts with; 0 without it. |
| `vertical-scrollbar` | TextField, ScrollView | `auto`, `always`, `hidden` | When the bar at the side shows. A TextField without the attribute shows none. |
| `wheel-step` | VisualElement, TextField, ScrollView, ListView | a number | The pixels one notch of the mouse wheel scrolls; 18 without it. |

## Properties

| Property | Values | Inherited | What it does |
|---|---|---|---|
| `display` | `flex \| grid \| none` | no | How the element places its children, or that it does not show at all. |
| `position` | `relative \| absolute` | no | Whether the element stands in its parent's row or column or apart from it. |
| `width` | `<length> \| <percentage> \| auto` | no | The width of the element with its padding and border. |
| `height` | `<length> \| <percentage> \| auto` | no | The height of the element with its padding and border. |
| `min-width` | `<length> \| <percentage> \| auto` | no | The smallest width; auto keeps the longest word whole. |
| `min-height` | `<length> \| <percentage> \| auto` | no | The smallest height; auto keeps the content whole. |
| `max-width` | `none \| <length> \| <percentage> \| auto` | no | The largest width. |
| `max-height` | `none \| <length> \| <percentage> \| auto` | no | The largest height. |
| `left` | `<length> \| <percentage> \| auto` | no | The distance from the parent's left edge, for an element with position: absolute. |
| `top` | `<length> \| <percentage> \| auto` | no | The distance from the parent's top edge, for an element with position: absolute. |
| `right` | `<length> \| <percentage> \| auto` | no | The distance from the parent's right edge, for an element with position: absolute. |
| `bottom` | `<length> \| <percentage> \| auto` | no | The distance from the parent's bottom edge, for an element with position: absolute. |
| `margin` | `[ <length> \| <percentage> \| auto ]{1,4}` | no | The space outside the border: top, right, bottom and left. |
| `margin-top` | `<length> \| <percentage> \| auto` | no | The space above the border. |
| `margin-right` | `<length> \| <percentage> \| auto` | no | The space to the right of the border. |
| `margin-bottom` | `<length> \| <percentage> \| auto` | no | The space below the border. |
| `margin-left` | `<length> \| <percentage> \| auto` | no | The space to the left of the border. |
| `padding` | `[ <length> \| <percentage> ]{1,4}` | no | The space between the border and the content: top, right, bottom and left. |
| `padding-top` | `<length> \| <percentage>` | no | The space between the top border and the content. |
| `padding-right` | `<length> \| <percentage>` | no | The space between the right border and the content. |
| `padding-bottom` | `<length> \| <percentage>` | no | The space between the bottom border and the content. |
| `padding-left` | `<length> \| <percentage>` | no | The space between the left border and the content. |
| `border-width` | `<length>{1,4}` | no | The thickness of the border: top, right, bottom and left. It shows with a border-color. |
| `border-top-width` | `<length>` | no | The thickness of the top border. |
| `border-right-width` | `<length>` | no | The thickness of the right border. |
| `border-bottom-width` | `<length>` | no | The thickness of the bottom border. |
| `border-left-width` | `<length>` | no | The thickness of the left border. |
| `border-radius` | `<length>{1,4}` | no | How round the corners are: top left, top right, bottom right and bottom left. |
| `border-top-left-radius` | `<length>` | no | How round the top left corner is. |
| `border-top-right-radius` | `<length>` | no | How round the top right corner is. |
| `border-bottom-right-radius` | `<length>` | no | How round the bottom right corner is. |
| `border-bottom-left-radius` | `<length>` | no | How round the bottom left corner is. |
| `flex-direction` | `row \| row-reverse \| column \| column-reverse` | no | Which way the children stand. |
| `flex-wrap` | `nowrap \| wrap \| wrap-reverse` | no | What happens to children that do not fit in one line. |
| `justify-content` | `flex-start \| start \| flex-end \| end \| center \| space-between \| space-around \| space-evenly` | no | Where the children stand along their row or column. |
| `align-items` | `auto \| flex-start \| start \| flex-end \| end \| center \| stretch \| baseline` | no | Where the children stand across their row or column. |
| `align-self` | `auto \| flex-start \| start \| flex-end \| end \| center \| stretch \| baseline` | no | Where this element stands across its parent's row or column. |
| `align-content` | `flex-start \| start \| flex-end \| end \| center \| stretch \| space-between \| space-around \| space-evenly` | no | How several lines of children share the space across them. |
| `flex-grow` | `<number>` | no | The element's share of the free space in its row or column; 0 takes none. |
| `flex-shrink` | `<number>` | no | The element's share of what is missing when the children do not fit; 0 keeps its size. |
| `flex-basis` | `<length> \| <percentage> \| auto` | no | The size along the row or column before growing and shrinking. |
| `flex` | `none \| auto \| <number> <number>? [ <length> \| <percentage> \| auto ]?` | no | flex-grow, flex-shrink and flex-basis in one. |
| `background-color` | `<color>` | no | The colour behind the content. |
| `border-color` | `<color>{1,4}` | no | The colour of the border: top, right, bottom and left. |
| `border-top-color` | `<color>` | no | The colour of the top border. |
| `border-right-color` | `<color>` | no | The colour of the right border. |
| `border-bottom-color` | `<color>` | no | The colour of the bottom border. |
| `border-left-color` | `<color>` | no | The colour of the left border. |
| `background-image` | `none \| <url> \| linear-gradient() \| radial-gradient() \| repeating-linear-gradient() \| repeating-radial-gradient()` | no | The picture or colour gradient behind the content. |
| `background-slice` | `<length>{1,4}` | no | The edges of the picture that keep their size while the middle stretches, in pixels of the picture: top, right, bottom and left. |
| `background-slice-scale` | `<number>` | no | How large the edges of background-slice are drawn; 1 is one pixel for each pixel of the picture. |
| `background-slice-repeat` | `[ stretch \| repeat \| round ]{1,2}` | no | What the edges and the middle of a sliced picture do: across and down. |
| `background-size` | `[ auto \| <length> ]{1,2}` | no | The width and height of one tile of the picture. |
| `background-repeat` | `repeat \| repeat-x \| repeat-y \| no-repeat` | no | Whether the picture repeats. |
| `background-scale` | `stretch-to-fill \| scale-to-fit \| scale-and-crop` | no | How the picture fits into the element. |
| `tint` | `<color>` | no | A colour the picture is multiplied by; white leaves it as it is. |
| `opacity` | `<number>` | no | How solid the element and what it holds are, from 0 to 1. |
| `rotate` | `none \| <angle>` | no | The turn clockwise about transform-origin: 90deg, 1rad, 0.5turn or 100grad. |
| `translate` | `none \| [ <length> \| <percentage> ]{1,2}` | no | The shift to the right and downwards after the layout; a percentage is of the element's own size. |
| `scale` | `none \| [ <number> \| <percentage> ]{1,3}` | no | The size after the layout about transform-origin: one factor, or one across and one down. |
| `transform-origin` | `[ <length> \| <percentage> ]{1,2}` | no | The point rotate and scale turn about, from the top left; the middle without the property. |
| `tooltip-delay` | `<time>` | no | How long the pointer rests before the tooltip shows, such as 500ms or 0.5s. |
| `overflow` | `visible \| hidden \| scroll` | no | What happens to content that does not fit. |
| `visibility` | `visible \| hidden` | yes | Whether the element shows; it keeps its room. |
| `color` | `<color> \| inherit` | yes | The colour of the text. |
| `font-size` | `<length> \| inherit` | yes | The size of the letters. |
| `font-family` | `<string> \| inherit` | yes | The font: a font file of the project or the name of a font family. |
| `font-style` | `normal \| italic \| bold \| bold-and-italic` | yes | Italic or bold letters. |
| `font-weight` | `normal \| bold \| <number>` | yes | The weight of the letters, from 1 to 1000. |
| `line-height` | `normal \| font-metrics \| <length> \| inherit` | yes | The distance from one line of text to the next in pixels. |
| `letter-spacing` | `<length>` | yes | The extra space between two letters. |
| `text-align` | `left \| center \| right \| justify \| start \| end \| inherit` | yes | Where the lines of text stand from side to side. |
| `vertical-align` | `top \| middle \| bottom \| inherit` | yes | Where the text stands from top to bottom. |
| `white-space` | `normal \| nowrap \| pre` | yes | Whether the text breaks into lines. |
| `text-overflow` | `clip \| ellipsis` | no | How a line that does not fit ends. |
| `overflow-wrap` | `normal \| anywhere` | yes | What happens to a word wider than the line. |
| `line-break` | `auto \| strict \| normal \| loose \| anywhere` | yes | How strictly the line breaks of Chinese and Japanese are chosen. |
| `lang` | `<string>` | yes | The language of the text, such as ja or de-CH. |
| `direction` | `auto \| ltr \| rtl` | yes | Which way the text runs. |
| `text-shadow` | `none \| <length>{2} <color>?` | yes | A shadow under the text: how far right, how far down and its colour. |
| `text-outline` | `<length> <color>?` | yes | A line around the letters: its thickness and colour. |
| `text-outline-color` | `<color>` | yes | The colour of the line around the letters. |
| `password-mask` | `<string>` | no | The one character a password field shows for each letter. |
| `transition` | `none \| [ <string> <time> <time>? [ linear \| ease \| ease-in \| ease-out \| ease-in-out ]? ]#` | no | How a property moves to a new value: its name, the time, a delay and the course. Commas separate several. |
| `cursor` | `auto \| default \| text \| pointer \| move \| crosshair \| not-allowed \| ew-resize \| ns-resize \| nesw-resize \| nwse-resize` | yes | The shape of the mouse pointer over the element. |
| `sound-focus` | `none \| <string> \| inherit` | yes | The sound when the focus moves to the element: a sound file or a sound group. |
| `sound-press` | `none \| <string> \| inherit` | yes | The sound when a press on the element begins. |
| `sound-confirm` | `none \| <string> \| inherit` | yes | The sound when the element is pressed. |
| `sound-cancel` | `none \| <string> \| inherit` | yes | The sound when the player goes back. |
| `sound-bus` | `default \| <string> \| inherit` | yes | The bus of the mixer the element's sounds play on. |
| `aspect-ratio` | `auto \| <number> [ / <number> ]?` | no | The width divided by the height, such as 16 / 9; it sets the side that has no size of its own. |
| `gap` | `[ normal \| <length> \| <percentage> ]{1,2}` | no | The space between rows and between columns of children. |
| `row-gap` | `normal \| <length> \| <percentage>` | no | The space between rows of children. |
| `column-gap` | `normal \| <length> \| <percentage>` | no | The space between columns of children. |
| `z-index` | `auto \| <integer>` | no | Which of the parent's children lies on top; a higher number is nearer. |
| `box-shadow` | `none \| [ inset? && <length>{2,4} && <color>? ]#` | no | A shadow around the element: how far right, how far down, how soft, how much larger and its colour. inset draws it inside. |
| `grid-template-columns` | `none \| [ <length> \| <percentage> \| <number>fr \| auto \| min-content \| max-content \| minmax() \| repeat() ]+` | no | The widths of the grid's columns; 1fr is a share of the free space. |
| `grid-template-rows` | `none \| [ <length> \| <percentage> \| <number>fr \| auto \| min-content \| max-content \| minmax() \| repeat() ]+` | no | The heights of the grid's rows; 1fr is a share of the free space. |
| `grid-auto-columns` | `[ <length> \| <percentage> \| <number>fr \| auto \| min-content \| max-content \| minmax() ]+` | no | The widths of columns that grid-template-columns does not name. |
| `grid-auto-rows` | `[ <length> \| <percentage> \| <number>fr \| auto \| min-content \| max-content \| minmax() ]+` | no | The heights of rows that grid-template-rows does not name. |
| `grid-auto-flow` | `[ row \| column ] \|\| dense` | no | In which order the children fill the grid. |
| `grid-column` | `[ auto \| <integer> \| span <integer>? ] [ / [ auto \| <integer> \| span <integer>? ] ]?` | no | The columns the element covers: the first line and the last. |
| `grid-column-start` | `auto \| <integer> \| span <integer>?` | no | The line of the grid at the element's left edge. |
| `grid-column-end` | `auto \| <integer> \| span <integer>?` | no | The line of the grid at the element's right edge. |
| `grid-row` | `[ auto \| <integer> \| span <integer>? ] [ / [ auto \| <integer> \| span <integer>? ] ]?` | no | The rows the element covers: the first line and the last. |
| `grid-row-start` | `auto \| <integer> \| span <integer>?` | no | The line of the grid at the element's top edge. |
| `grid-row-end` | `auto \| <integer> \| span <integer>?` | no | The line of the grid at the element's bottom edge. |
| `justify-items` | `auto \| flex-start \| start \| flex-end \| end \| center \| stretch \| baseline` | no | Where the children stand from side to side in their cells of the grid. |
| `justify-self` | `auto \| flex-start \| start \| flex-end \| end \| center \| stretch \| baseline` | no | Where this element stands from side to side in its cell of the grid. |

## States of a selector

| State | When it holds |
|---|---|
| `:hover` | While the pointer is over the element or something in it. |
| `:active` | While the element is pressed. |
| `:focus` | While the element has the focus of the keyboard or gamepad. |
| `:disabled` | While the element or one around it takes no input. |
| `:checked` | While a Toggle is on. |
| `:root` | The document itself; variables such as --accent stand here. |
| `:enabled` | While the element takes input. |
| `:selected` | The selected row of a list or choice of a Dropdown. |

## Conditions of @media

| Condition | Takes | When it holds |
|---|---|---|
| `profile` | desktop, handheld, console or a profile of the game | The kind of device the game runs on. |
| `platform` | macos, windows, linux, android, ios or web | The system the game runs on. |
| `size` | compact, medium or expanded | The width of the document: compact below 600, medium below 1200. |
| `locale` | a language such as de or de-CH | The language the game shows. |
| `dir` | ltr or rtl | Which way the language is written. |
| `direction` | ltr or rtl | The same as dir. |
| `min-width` | a length | The document is at least this wide. |
| `max-width` | a length | The document is at most this wide. |
| `min-height` | a length | The document is at least this high. |
| `max-height` | a length | The document is at most this high. |
| `safe-area` | none, inset, top, right, bottom or left | Whether a notch or a rounded corner takes room at an edge. |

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
