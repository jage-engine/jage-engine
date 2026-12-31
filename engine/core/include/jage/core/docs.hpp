#pragma once
#include <span>
#include <string>
#include <string_view>

#include "jage/core/registry.hpp"

namespace jage::core {

// Generated documentation sections: `jage docs --out <dir>` writes them, docs_current.py compares them.
using DocsFn = void (*)(std::string& out);

struct DocsSection {
    std::string_view file;  // relative file name inside the output directory, e.g. "components.md"
    DocsFn fn;
};

extern Registry<DocsSection> docs_section_registry;

[[nodiscard]] std::span<const DocsSection> docs_sections() noexcept;  // sorted by file
// A doc line as XML text (&, <, > escaped): the C# summaries the compiler reads into Jage.Runtime.xml.
[[nodiscard]] std::string xml_text(std::string_view text);

}  // namespace jage::core

#define JAGE_DOCS_SECTION(file, fn) \
    JAGE_REGISTER(::jage::core::docs_section_registry, ::jage::core::DocsSection{file, fn})
