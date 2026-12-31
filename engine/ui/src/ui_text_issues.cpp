// The faults of a stylesheet or a markup file for its import and for a build (manual 13, "A fault in a sheet").
#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/stylesheet.hpp"

namespace jage::ui {
namespace {
void check_import(const assets::ImportInput& in, assets::ImportOutput& out) {
    for (const MarkupIssue& i : ui_text_issues(in.relative, std::string_view(reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size())))
        out.warnings.push_back("line " + std::to_string(i.line) + ": " + i.message);
}

// The parsers know values as well as names, so every revision of the engine reads the files again.
std::uint32_t check_version() {
    static const std::uint32_t version = [] {
        std::uint64_t h = core::hash_combine(core::fnv1a64("ui text 1"), core::build_revision());
        for (const std::string_view name : known_properties()) h = core::hash_combine(h, core::fnv1a64(name));
        return static_cast<std::uint32_t>(h ^ (h >> 32)) | 1u;
    }();
    return version;
}

[[maybe_unused]] const bool kCheckRegistered = (assets::register_ui_text_check(&check_import, &check_version), true);
}  // namespace

std::vector<MarkupIssue> ui_text_issues(std::string_view path, std::string_view text) {
    std::string ending(platform::extension(path));
    for (char& c : ending) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    std::vector<MarkupIssue> out;
    if (ending == ".uss") {
        Stylesheet sheet;
        std::vector<StyleIssue> issues;
        (void)sheet.parse(text, issues, path);
        for (StyleIssue& i : issues) out.push_back(MarkupIssue{i.line, std::move(i.message)});
    } else if (ending == ".uxml" || (ending == ".xml" && text.find("<UI") != std::string_view::npos)) {
        MarkupDocument document;
        const bool opens = parse_markup(text, document, path);
        for (MarkupIssue& i : document.issues) out.push_back(MarkupIssue{i.line, std::move(i.message) + (opens ? "" : ": the document does not open")});
    }
    return out;
}

}  // namespace jage::ui
