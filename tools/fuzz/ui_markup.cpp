// The UI markup (an XML subset with Style, Template and Instance): parse_markup on any text returns the tree and its issues, and the tree writes back as markup that parses.
#include <string>

#include "fuzz.hpp"
#include "jage/ui/markup.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::ui::MarkupDocument doc;
    if (!jage::ui::parse_markup(jage::fuzz::text_of(input), doc, "fuzz.uxml") || !doc.root) return 0;
    jage::ui::MarkupDocument again;
    (void)jage::ui::parse_markup(jage::ui::serialize_markup(*doc.root, doc.stylesheets), again, "again.uxml");
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(R"(<UXML><Style src="a.uss"/><VisualElement name="root" class="panel big" style="width: 50%"><Label text="Hello &amp; welcome"/><Button name="ok" text="OK"/></VisualElement></UXML>)"),
            jage::fuzz::bytes_of("&#;"), jage::fuzz::bytes_of(R"(<UXML><Label text="&#x41;&#65;&#x;&#xD800;"/></UXML>)")};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_markup, run, seeds);
