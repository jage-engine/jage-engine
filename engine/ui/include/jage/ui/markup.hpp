#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/ui/element.hpp"

// Markup documents: an XML subset with Style, Template and Instance elements; `serialize` writes the tree back.
namespace jage::ui {

// The xmlns of <UI>, by which a code editor finds the schema of markup; the parser reads a file with it and without it alike.
inline constexpr std::string_view kMarkupNamespace = "urn:jage:ui";

struct MarkupIssue { int line = 0; std::string message; int column = 0; IssueKind kind = IssueKind::Syntax; };
struct MarkupDocument {
    ElementPtr root;                        // a VisualElement holding the top-level elements
    std::vector<std::string> stylesheets;   // src attributes of <Style> in order
    std::vector<MarkupIssue> issues;
};

// The start tags of the file in its order, for what reads the file and not the tree (`jage ui check`).
struct MarkupAttribute {
    std::string name, value;
    std::size_t at = 0, value_at = 0;    // offsets in the source
    std::vector<std::uint32_t> origins;  // the source offset of each byte of `value` where an entity was decoded, else empty
    [[nodiscard]] std::size_t offset(std::size_t in_value) const noexcept { return in_value < origins.size() ? origins[in_value] : value_at + in_value; }
};
struct MarkupTag {
    std::string type;
    std::size_t at = 0;
    int parent = -1;  // the tag it stands in, by index
    std::vector<MarkupAttribute> attributes;
    [[nodiscard]] const MarkupAttribute* attribute(std::string_view key) const noexcept { for (const MarkupAttribute& a : attributes) if (a.name == key) return &a; return nullptr; }
};

[[nodiscard]] bool parse_markup(std::string_view source, MarkupDocument& out, std::string_view name = {}, std::vector<MarkupTag>* tags = nullptr);
// What stands between the < and the > of the first start tag, behind prolog and comments; empty without one.
[[nodiscard]] std::string_view first_tag(std::string_view text) noexcept;
// Whether a file is markup: every `.uxml`, and an `.xml` file whose first element is a UI, UXML or VisualElement. The endings count in any case.
[[nodiscard]] bool is_markup(std::string_view path, std::string_view text);
// What the game's screens leave out of a stylesheet or a markup file, by its ending, as their parsers say it with the line (manual 13, "A fault
// in a sheet"). A file that is_markup does not take has none.
[[nodiscard]] std::vector<MarkupIssue> ui_text_issues(std::string_view path, std::string_view text);
[[nodiscard]] std::string serialize_markup(const Element& root, const std::vector<std::string>& stylesheets = {});
[[nodiscard]] std::string escape_markup(std::string_view text);

}  // namespace jage::ui
