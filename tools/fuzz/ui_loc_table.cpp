// The localisation tables a translator sends back: parse_table (RFC 4180 CSV and TSV) and import_table into a source with two languages, applied and as a dry run.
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
    if (input.empty()) return 0;
    const char separator = (input[0] & 1) != 0 ? ',' : '\t';
    const std::string_view text = jage::fuzz::text_of(input.subspan(1));
    (void)jage::ui::parse_table(text, separator);
    for (const bool apply : {false, true}) {
        jage::text::LocalizationSource s = source();
        jage::ui::ImportDiff diff;
        std::string error;
        (void)jage::ui::import_table(s, text, separator, diff, error, apply);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::Bytes csv = {1};
    const jage::fuzz::Bytes text = jage::fuzz::bytes_of("Key,Type,Desc,en,de\ngreeting,Text,A hello,\"Hello, {0}\",\"Hallo, {0}\"\ncount,Text,,#one,\n");
    csv.insert(csv.end(), text.begin(), text.end());
    return {csv};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_loc_table, run, seeds);
