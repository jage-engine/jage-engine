#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/ui/element.hpp"

// Markup documents: an XML subset with Style, Template and Instance elements; `serialize` writes the tree back.
namespace jage::ui {

struct MarkupIssue { int line = 0; std::string message; };
struct MarkupDocument {
    ElementPtr root;                        // a VisualElement holding the top-level elements
    std::vector<std::string> stylesheets;   // src attributes of <Style> in order
    std::vector<MarkupIssue> issues;
};

[[nodiscard]] bool parse_markup(std::string_view source, MarkupDocument& out, std::string_view name = {});
// What the game's screens leave out of a stylesheet or a markup file, by its ending, as their parsers say it with the line (manual 13, "A fault
// in a sheet"). An `.xml` file without a <UI> element is no markup and has none.
[[nodiscard]] std::vector<MarkupIssue> ui_text_issues(std::string_view path, std::string_view text);
[[nodiscard]] std::string serialize_markup(const Element& root, const std::vector<std::string>& stylesheets = {});
[[nodiscard]] std::string escape_markup(std::string_view text);

}  // namespace jage::ui
