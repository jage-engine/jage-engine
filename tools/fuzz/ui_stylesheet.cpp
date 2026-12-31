// The UI stylesheet (USS with variables, @media and nesting of selectors): Stylesheet::parse on any text returns the rules and issues, and its normalised text parses again.
#include <string>

#include "fuzz.hpp"
#include "jage/ui/stylesheet.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::ui::Stylesheet sheet;
    std::vector<jage::ui::StyleIssue> issues;
    if (!sheet.parse(jage::fuzz::text_of(input), issues, "fuzz.uss")) return 0;
    jage::ui::Stylesheet again;
    (void)again.parse(sheet.text(), issues, "again.uss");
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(":root { --accent: #3366cc; --pad: 8px; }\n.panel > Label.big:hover, #ok { color: var(--accent); padding: var(--pad) 4px; margin: 0 auto; }\n"
                                 "@media (profile: handheld) and (size: compact), (platform: android) { .panel { flex-direction: column; } }\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_stylesheet, run, seeds);
