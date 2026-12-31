// The localisation workbook a translator sends back (a zip of XML sheets): import_xlsx into a source with two languages, applied and as a dry run.
#include <string>

#include "fuzz.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/loc_tools.hpp"

namespace {

jage::text::LocalizationSource source() {
    jage::text::LocalizationSource s;
    s.base_language = "en";
    (void)s.add_language("en", "English");
    (void)s.add_language("de", "Deutsch");
    (void)s.define("greeting");
    return s;
}

int run(std::span<const std::uint8_t> input) {
    for (const bool apply : {false, true}) {
        jage::text::LocalizationSource s = source();
        jage::ui::ImportDiff diff;
        std::string error;
        (void)jage::ui::import_xlsx(s, input, diff, error, apply);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::text::LocalizationSource s = source();
    (void)s.tables["en"].entry("greeting");
    return {jage::ui::export_xlsx(s)};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_loc_xlsx, run, seeds);
