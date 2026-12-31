#include "jage/core/docs.hpp"

namespace jage::core {

constinit Registry<DocsSection> docs_section_registry{"docs sections", "core", [](const DocsSection& s) noexcept { return s.file; }};

std::span<const DocsSection> docs_sections() noexcept { return docs_section_registry.all(); }

std::string xml_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

}  // namespace jage::core
