#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The manual's Markdown as static HTML pages without script (manual 02, "Manual pages").
namespace jage::core {

// Where a page leaves the subset: its line (from 1) and the construct.
struct MarkdownError {
    std::size_t line = 0;
    std::string what;
};

// A link to a page ("14-editor.md", "../guides/01-quickstart.md") or an anchor, and its line; `file` is empty for an anchor on the same page.
struct MarkdownLink {
    std::size_t line = 0;
    std::string file, page, anchor;
};

// A heading as the page shows it: its level, its id and its text without code and emphasis marks.
struct MarkdownHeading {
    int level = 0;
    std::string id, text;
};

// A picture of a page and its line: the file as written and the text that stands for it.
struct MarkdownImage {
    std::size_t line = 0;
    std::string file, alt;
};

// What a page shows for a picture's file: its address and its size on the page; no address when there is no such picture.
struct MarkdownPicture {
    std::string address;
    std::size_t width = 0, height = 0;
};

// A page's body: the HTML between <main> and </main>, its links, headings and pictures in order.
struct MarkdownBody {
    std::string html;
    std::vector<MarkdownLink> links;
    std::vector<MarkdownHeading> headings;
    std::vector<MarkdownImage> images;
};

// The page a link's file becomes, empty when it is no page of the set.
using MarkdownPageOf = std::function<std::string(std::string_view file)>;

using MarkdownPictureOf = std::function<MarkdownPicture(std::string_view file)>;

// The body of one page of the subset; `page_of` names a link's page; false with the line of anything outside the subset.
// A picture, ![text](file), is in the subset only for a caller that names pictures with `picture_of`.
[[nodiscard]] bool markdown_to_body(std::string_view markdown, const MarkdownPageOf& page_of, MarkdownBody& out, MarkdownError& error, const MarkdownPictureOf& picture_of = {});

// One page of the manual's subset (manual 02, "Manual pages"); false with the line of anything outside it; `chapter_links` collects chapter links.
[[nodiscard]] bool markdown_to_html(std::string_view markdown, std::string_view title, std::string& html, MarkdownError& error, std::vector<MarkdownLink>* chapter_links = nullptr);

// Text for one cell of a generated Markdown table: a | inside it written as \| so that it stays in its cell, inside a code span too.
[[nodiscard]] std::string markdown_table_cell(std::string_view text);

// The page a chapter file becomes: "14-editor.md" gives "14-editor.html", "00-index.md" gives "index.html"; empty for any other name.
[[nodiscard]] std::string chapter_page_name(std::string_view markdown_file);

// One documentation page for llms.txt and llms-full.txt (manual 14, "The documentation portal").
struct LlmsPage {
    std::string group;     // "getting-started", "user-guide", "api" or "reference"
    std::string title;     // link text in llms.txt
    std::string path;      // relative Markdown path ("guides/01-quickstart.md", "api/cli.md", "manual/01-building-and-cli.md")
    std::string summary;   // one-line description; empty falls back to first_markdown_sentence(markdown)
    std::string markdown;  // page Markdown with leading front matter removed
};

// Removes leading --- ... --- front matter and normalises line endings to LF.
[[nodiscard]] std::string strip_markdown_front_matter(std::string_view markdown);

// The first sentence of a page's opening prose paragraph, empty when a table or subheading comes first.
[[nodiscard]] std::string first_markdown_sentence(std::string_view markdown);

// The llmstxt.org index for the portal's pages, grouped in reading order; `reference` titles the chapters' group.
[[nodiscard]] std::string build_llms_index(std::string_view version, std::span<const LlmsPage> pages, std::string_view reference = "Engine reference");

// One combined Markdown file holding every page in reading order under its heading with its relative path.
[[nodiscard]] std::string build_llms_full(std::string_view version, std::span<const LlmsPage> pages);

}  // namespace jage::core
