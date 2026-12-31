#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ui/style.hpp"

// The words of markup files and stylesheets. The parsers read them from these tables, and so do the reference (docs/api/ui.md), the schema
// and the data for code editors (code_files.cpp) and `jage ui check` (manual 13, "The words of a screen").
namespace jage::ui {

// A word a value takes; `value` is what the parser makes of it (an enum's value, where the property or the attribute has one).
struct WordValue { std::string_view name; std::uint8_t value = 0; std::string_view description; };

enum class AttributeKind : std::uint8_t {
    Text,      // any text
    Name,      // an element's name, without a '.'
    Classes,   // names of classes between spaces
    Style,     // declarations as in a stylesheet
    Boolean,   // true or false
    Number,
    Integer,
    Word,      // one of the attribute's words
    OpenWord,  // one of the attribute's words or another text
    Asset,     // a file, an address of an asset or a sprite
    Term,      // a key of the localisation tables
    Terms,     // keys between commas
    Binding,   // a path into the document's data
    Device,    // a device class or `active`
    Glyphs,    // names of input glyphs between spaces
    Template,  // the name of a <Template> above in the same file
};
struct AttributeInfo {
    std::string_view name;
    std::string_view elements;  // the elements that read it, between spaces; empty: every element of the tree
    AttributeKind kind = AttributeKind::Text;
    std::span<const WordValue> words;
    std::string_view description;
};
// Sorted by name; `UI` and `Style` are elements of the file and none of the tree.
[[nodiscard]] std::span<const AttributeInfo> attributes() noexcept;
// Null when the element does not read it.
[[nodiscard]] const AttributeInfo* attribute_info(std::string_view element, std::string_view name) noexcept;
[[nodiscard]] bool attribute_applies(const AttributeInfo& attribute, std::string_view element) noexcept;
// Every word the attribute offers, the names of devices and glyphs included; empty where any text goes.
[[nodiscard]] std::vector<WordValue> attribute_words(const AttributeInfo& attribute);
// Whether the attribute takes the text; `why` says what it wants.
[[nodiscard]] bool attribute_takes(const AttributeInfo& attribute, std::string_view value, std::string& why);

// The word tables the runtime reads; of picking, scrolling and its bars the first word is the one that holds without the attribute.
[[nodiscard]] std::span<const WordValue> picking_words() noexcept;       // 1 picks, 0 lets the pointer through
[[nodiscard]] std::span<const WordValue> scroll_mode_words() noexcept;   // ScrollMode
[[nodiscard]] std::span<const WordValue> scrollbar_words() noexcept;     // ScrollbarMode
[[nodiscard]] std::span<const WordValue> touch_scroll_words() noexcept;  // TouchScrollMode
[[nodiscard]] std::span<const WordValue> navigation_words() noexcept;    // ButtonNavigation, 0 for a button without the attribute
[[nodiscard]] std::uint8_t word_value(std::span<const WordValue> words, std::string_view text, std::uint8_t otherwise) noexcept;

enum class ScrollMode : std::uint8_t { Vertical, Horizontal, Both };
enum class ScrollbarMode : std::uint8_t { Auto, Always, Hidden };
enum class TouchScrollMode : std::uint8_t { Clamped, Elastic, Unrestricted };
enum class ButtonNavigation : std::uint8_t { None, Back, Tab };

struct PropertyInfo {
    PropertyId id = PropertyId::Unknown;
    std::string_view name;
    bool inherits = false;
    std::string_view syntax;           // the values in the notation of the CSS specifications
    std::span<const WordValue> words;  // the keywords among them
    std::string_view description;
    bool takes_inherit = false;        // the word inherit, for the value of the element around it
};
// One row per PropertyId in its order, without Unknown.
[[nodiscard]] std::span<const PropertyInfo> properties() noexcept;
[[nodiscard]] const PropertyInfo* property_info(PropertyId id) noexcept;
[[nodiscard]] const PropertyInfo* property_info(std::string_view name) noexcept;

struct ColorName { std::string_view name; std::uint32_t rgb; };
[[nodiscard]] std::span<const ColorName> color_names() noexcept;  // `transparent` stands beside them

// The states a selector asks for; `value` is the Pseudo bit.
[[nodiscard]] std::span<const WordValue> pseudo_classes() noexcept;
struct MediaFeatureInfo { std::string_view name, values, description; };
[[nodiscard]] std::span<const MediaFeatureInfo> media_features() noexcept;

// The tables as the first part of docs/api/ui.md.
[[nodiscard]] std::string vocabulary_reference();

}  // namespace jage::ui
