#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/markdown.hpp"

// The documentation portal `jage manual html` writes (manual 14, "The documentation portal").
namespace jage::editor::manual_site {

// The folders of Markdown the portal is made of, an empty one left out, and the XML documentation files of its C# API page.
struct Sources {
    std::string manual, guides, api;
    std::vector<std::string> csharp;
    bool public_pages = false;  // the chapters are a user's manual, not the engine reference
    // relative to the portal's folder: the folder whose manual/, guides/ and api/ hold the Markdown, which the pages link there with llms.txt and llms-full.txt; empty copies it all into the portal
    std::string markdown;
};

// A game-creator guide as learn-index.json names it; `page` is relative to the portal's folder.
struct Guide {
    std::string id, title, summary, category, level, page;
    std::int64_t minutes = 0;
};

// Writes the portal into `out`, printing each error with its file and line; the process exit code.
[[nodiscard]] int write(const Sources& sources, std::string_view out);

// The C# API page's body from the compiler's XML documentation files: a section per namespace, a heading per type; false with the reason.
[[nodiscard]] bool csharp_api_body(const std::vector<std::string>& xml_files, core::MarkdownBody& body, std::string& error, std::string* markdown = nullptr);

// The guides of the portal in `folder` from its learn-index.json; false with the sentence when it holds none that can be read.
[[nodiscard]] bool read_guides(std::string_view folder, std::vector<Guide>& out, std::string& error);

}  // namespace jage::editor::manual_site
