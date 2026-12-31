#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "cldr_samples.hpp"
#include "test_support.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "jage/text/bidi.hpp"
#include "jage/text/language.hpp"
#include "jage/text/natural.hpp"
#include "jage/text/parameters.hpp"
#include "jage/text/plural.hpp"
#include "jage/text/rtl.hpp"
#include "jage/text/unicode.hpp"
#include "jage/platform/process.hpp"

namespace t = jage::text;
namespace p = jage::platform;

namespace {
std::string visual(std::string_view s) { return t::rtl_to_visual(s); }
bool parse_class(std::string_view s, t::BidiClass& c) {
    static constexpr const char* names[] = {"L", "R", "AL", "EN", "ES", "ET", "AN", "CS", "NSM", "BN", "B", "S", "WS", "ON", "LRE", "LRO", "RLE", "RLO", "PDF", "LRI", "RLI", "FSI", "PDI"};
    for (int i = 0; i < 23; ++i) if (s == names[i]) { c = static_cast<t::BidiClass>(i); return true; }
    return false;
}
}  // namespace

JAGE_TEST(unicode, classes_mirrors_brackets_and_utf8) {
    JAGE_CHECK(std::string(t::unicode_version()) == "17.0.0");
    JAGE_CHECK(t::bidi_class('a') == t::BidiClass::L && t::bidi_class(0x05D0) == t::BidiClass::R && t::bidi_class(0x0627) == t::BidiClass::AL);
    JAGE_CHECK(t::bidi_class(0x0660) == t::BidiClass::AN && t::bidi_class('5') == t::BidiClass::EN && t::bidi_class(0x064E) == t::BidiClass::NSM);
    JAGE_CHECK(t::bidi_class(0xFEFB) == t::BidiClass::AL && t::bidi_class(0x10800) == t::BidiClass::R);
    JAGE_CHECK(t::bidi_class(0x05C8) == t::BidiClass::R && t::bidi_class(0x086B) == t::BidiClass::AL);  // @missing defaults
    JAGE_CHECK(t::mirror('(') == ')' && t::mirror(0xAB) == 0xBB && t::mirror('a') == 'a');
    char32_t pair = 0;
    JAGE_CHECK(t::paired_bracket('[', pair) == 1 && pair == ']');
    JAGE_CHECK(t::paired_bracket('}', pair) == 2 && pair == '{');
    JAGE_CHECK(t::paired_bracket('<', pair) == 0);
    std::vector<char32_t> cps;
    t::utf8_decode("aä€\U0001F600", cps);
    JAGE_CHECK(cps.size() == 4 && cps[1] == 0xE4 && cps[2] == 0x20AC && cps[3] == 0x1F600);
    JAGE_CHECK(t::utf8_encode(cps) == "aä€\U0001F600");
    cps.clear();
    t::utf8_decode("\xff" "x", cps);
    JAGE_CHECK(cps.size() == 2 && cps[0] == 0xFFFD && cps[1] == 'x');
}

// utf8_first is the first code point utf8_decode appends: valid, broken, cut and empty texts.
JAGE_TEST(unicode, utf8_first_is_the_first_decoded_code_point) {
    for (const std::string_view text : {std::string_view("a"), std::string_view("\xC3\xA4x"), std::string_view("\xE2\x82\xAC"), std::string_view("\xF0\x9F\x98\x80"), std::string_view("\xff" "x"),
                                        std::string_view("\xE2\x82"), std::string_view("\xC3" "x"), std::string_view("\xED\xA0\x80")}) {
        std::vector<char32_t> cps;
        t::utf8_decode(text, cps);
        JAGE_CHECK(!cps.empty() && t::utf8_first(text) == cps[0]);
    }
    JAGE_CHECK(t::utf8_first("") == 0xFFFD);
}

JAGE_TEST(shaper, arabic_letters_take_their_contextual_forms) {
    JAGE_CHECK(t::shape_arabic("سلام") == "ﺳﻼﻡ");
    JAGE_CHECK(t::shape_arabic("باب") == "ﺑﺎﺏ");
    JAGE_CHECK(t::shape_arabic("ببب") == "ﺑﺒﺐ");
    JAGE_CHECK(t::shape_arabic("ب ب") == "ﺏ ﺏ");
    // lam-alef ligatures for every alef
    JAGE_CHECK(t::shape_arabic("لا") == "ﻻ" && t::shape_arabic("لآ") == "ﻵ" && t::shape_arabic("لأ") == "ﻷ" && t::shape_arabic("لإ") == "ﻹ" && t::shape_arabic("بلا") == "ﺑﻼ");
    // harakat are transparent and kept
    JAGE_CHECK(t::shape_arabic("بِسْمِ") == "ﺑِﺴْﻢِ" && t::shape_arabic("بِسْمِ", true) == "ﺑﺴﻢ" && t::shape_arabic("لَا") == "ﻻَ");
    // Persian and Urdu letters use the extended forms
    JAGE_CHECK(t::shape_arabic("پپپ") == "ﭘﭙﭗ" && t::shape_arabic("گک") == "ﮔﮏ" && t::shape_arabic("ی") == "ﯼ");
    // join-causing characters and unshapable letters
    JAGE_CHECK(t::shape_arabic("بـ") == "ﺑـ" && t::shape_arabic("ب‍") == "ﺑ‍" && t::shape_arabic("ب‌ب") == "ﺏ‌ﺏ");
    JAGE_CHECK(t::shape_arabic("بࢠب") == "ﺏࢠﺏ" && t::shape_arabic("שלום") == "שלום");
    JAGE_CHECK(t::joining_type(0x0628) == t::JoiningType::DualJoining && t::joining_type(0x0627) == t::JoiningType::RightJoining);
    JAGE_CHECK(t::joining_type(0x064E) == t::JoiningType::Transparent && t::joining_type(0x0640) == t::JoiningType::JoinCausing && t::joining_type('a') == t::JoiningType::NonJoining);
}

JAGE_TEST(rtl, visual_order_tags_digits_and_wrapping) {
    JAGE_CHECK(visual("שלום עולם") == "םלוע םולש");
    JAGE_CHECK(visual("مرحبا بالعالم") == "ﻢﻟﺎﻌﻟﺎﺑ ﺎﺒﺣﺮﻣ");
    JAGE_CHECK(visual("Hello שלום 123") == "123 םולש Hello");
    JAGE_CHECK(visual("שלום Version 2.5") == "Version 2.5 םולש");
    JAGE_CHECK(visual("(שלום)") == "(םולש)" && visual("שלום [abc]") == "[abc] םולש" && visual("«אב»") == "«בא»");
    t::RtlOptions options;
    options.digits = t::RtlDigits::ArabicIndic;
    JAGE_CHECK(t::rtl_to_visual("عدد 12", options) == "١٢ ﺩﺪﻋ");
    options.digits = t::RtlDigits::ExtendedArabicIndic;
    JAGE_CHECK(t::rtl_to_visual("عدد 12", options) == "۱۲ ﺩﺪﻋ");
    JAGE_CHECK(visual("عدد 12") == "12 ﺩﺪﻋ");
    options = t::RtlOptions{};
    options.direction = t::TextDirection::Auto;
    JAGE_CHECK(t::rtl_to_visual("Hello שלום", options) == "Hello םולש");
    JAGE_CHECK(visual("Hello שלום") == "םולש Hello");
    JAGE_CHECK(t::rtl_to_visual("plain", options) == "plain");
    // combining marks follow their base in visual order
    JAGE_CHECK(visual("אבּ") == "בּא");
    JAGE_CHECK(t::rtl_to_right_to_left("אבּ") == "אּב");
    // right-to-left layout reverses every line
    JAGE_CHECK(t::rtl_to_right_to_left("Hello שלום") == "olleH שלום");
    JAGE_CHECK(visual("אב\nגד") == "בא\nדג" && t::rtl_to_right_to_left("אב\r\nגד") == "אב\nגד");
    // explicit formatting characters are dropped
    JAGE_CHECK(visual("‏שלום ⁦abc⁩") == "abc םולש");
    // tags stay balanced around reordered text
    JAGE_CHECK(visual("<b>שלום</b> עולם") == "םלוע <b>םולש</b>");
    JAGE_CHECK(visual("<color=red>abc שלום</color>") == "<color=red>םולש abc</color>");
    JAGE_CHECK(visual("שלום <b>abc</b> עולם") == "םלוע <b>abc</b> םולש");
    JAGE_CHECK(visual("<#ff0000>אב</color>") == "<#ff0000>בא</color>");
    // spans split when their text is reordered apart
    JAGE_CHECK(visual("<b>אב abc</b> ג") == "ג <b>abc בא</b>");
    JAGE_CHECK(visual("<b>abc</b> x <b>שלום</b>") == "<b>םולש</b> <b>abc</b> x");
    JAGE_CHECK(visual("שלום <sprite=1> עולם") == "םלוע <sprite=1> םולש");
    options = t::RtlOptions{};
    options.rich_text = false;
    JAGE_CHECK(t::rtl_to_visual("אב<b>", options) == "<b>בא");
    JAGE_CHECK(visual("אב<b>") == "בא<b>");
    options = t::RtlOptions{};
    options.max_line_length = 3;
    JAGE_CHECK(t::rtl_to_visual("אבג דהו זחט", options) == "גבא\nוהד\nטחז");
    // a layout engine wraps with a measure function
    t::RtlTextProcessor p;
    p.prepare("אבג דהו זחט");
    std::vector<int> starts;
    p.break_lines(3.5f, [](std::string_view s) { std::vector<char32_t> c; t::utf8_decode(s, c); return static_cast<float>(c.size()); }, starts);
    JAGE_CHECK(starts.size() == 2 && p.build(t::RtlLayout::LeftToRight, starts) == "גבא\nוהד\nטחז");
    JAGE_CHECK(t::contains_right_to_left("abc שלום") && !t::contains_right_to_left("abc 123"));
}

JAGE_TEST(bidi_character_test, every_line_of_the_unicode_conformance_file_passes) {
    std::string text;
    JAGE_CHECK(read_gzip(fixture("BidiCharacterTest-17.0.0.txt.gz"), text));
    t::BidiResolver resolver;
    std::size_t total = 0, failures = 0;
    std::vector<char32_t> cps;
    std::vector<t::BidiClass> classes;
    std::vector<std::uint8_t> line_levels;
    std::vector<int> kept, order;
    for (const std::string_view raw : split(text, '\n')) {
        const std::string_view line = trim(raw);
        if (line.empty() || line[0] == '#') continue;
        ++total;
        const std::vector<std::string_view> fields = split(line, ';');
        cps.clear(); classes.clear();
        for (const std::string_view hex : split(fields[0], ' ')) { const char32_t cp = static_cast<char32_t>(std::strtoul(std::string(hex).c_str(), nullptr, 16)); cps.push_back(cp); classes.push_back(t::bidi_class(cp)); }
        const int direction = std::atoi(std::string(fields[1]).c_str());
        const int expected_paragraph = std::atoi(std::string(fields[2]).c_str());
        const std::vector<std::string_view> expected_levels = split(fields[3], ' ');
        const std::string_view expected_order = trim(fields[4]);
        const int n = static_cast<int>(cps.size());
        resolver.resolve(cps, classes, direction == 2 ? -1 : direction);
        std::string error;
        if (resolver.paragraph_level() != expected_paragraph) error = "paragraph level";
        line_levels.assign(static_cast<std::size_t>(n), 0);
        resolver.line_levels(0, n, line_levels.data());
        kept.clear();
        for (int i = 0; i < n && error.empty(); ++i) {
            const bool removed = t::BidiResolver::is_removed(classes[static_cast<std::size_t>(i)]);
            const std::string actual = removed ? "x" : std::to_string(line_levels[static_cast<std::size_t>(i)]);
            if (actual != expected_levels[static_cast<std::size_t>(i)]) error = "level of " + std::to_string(i) + ": " + actual;
            if (!removed) kept.push_back(i);
        }
        if (error.empty()) {
            std::vector<std::uint8_t> kept_levels(kept.size());
            for (std::size_t i = 0; i < kept.size(); ++i) kept_levels[i] = line_levels[static_cast<std::size_t>(kept[i])];
            order.assign(kept.size(), 0);
            t::BidiResolver::reorder(kept_levels.data(), static_cast<int>(kept.size()), order.data());
            std::string actual;
            for (std::size_t i = 0; i < kept.size(); ++i) { if (i > 0) actual += ' '; actual += std::to_string(kept[static_cast<std::size_t>(order[i])]); }
            if (actual != expected_order) error = "order " + actual;
        }
        if (!error.empty()) { if (failures < 10) std::printf("    %s -> %s\n", std::string(line).c_str(), error.c_str()); ++failures; }
    }
    std::printf("    %zu lines, %zu failures\n", total, failures);
    JAGE_CHECK(total > 90000 && failures == 0);
}

JAGE_TEST(bidi_test, every_class_sequence_of_BidiTest_passes) {
    std::string text;
    JAGE_CHECK(read_gzip(fixture("BidiTest-17.0.0.txt.gz"), text));
    t::BidiResolver resolver;
    std::vector<std::string> expected_levels;
    std::vector<int> expected_order;
    std::size_t total = 0, failures = 0;
    std::vector<t::BidiClass> classes;
    std::vector<std::uint8_t> line_levels;
    std::vector<int> kept, order;
    for (const std::string_view raw : split(text, '\n')) {
        const std::string_view line = trim(raw.substr(0, raw.find('#')));
        if (line.empty()) continue;
        if (line[0] == '@') {
            const std::size_t colon = line.find(':');
            const std::string_view key = line.substr(1, colon - 1), value = trim(line.substr(colon + 1));
            if (key == "Levels") { expected_levels.clear(); for (const std::string_view s : split(value, ' ')) if (!s.empty()) expected_levels.emplace_back(s); }
            else if (key == "Reorder") { expected_order.clear(); for (const std::string_view s : split(value, ' ')) if (!s.empty()) expected_order.push_back(std::atoi(std::string(s).c_str())); }
            continue;
        }
        const std::size_t semi = line.find(';');
        classes.clear();
        for (const std::string_view s : split(trim(line.substr(0, semi)), ' ')) { t::BidiClass c; if (!s.empty() && parse_class(s, c)) classes.push_back(c); }
        const int bitset = std::atoi(std::string(trim(line.substr(semi + 1))).c_str());
        const int n = static_cast<int>(classes.size());
        for (int bit = 0; bit < 3; ++bit) {
            if ((bitset & (1 << bit)) == 0) continue;
            const int forced = bit == 0 ? -1 : bit == 1 ? 0 : 1;
            ++total;
            resolver.resolve({}, classes, forced);
            line_levels.assign(static_cast<std::size_t>(n), 0);
            resolver.line_levels(0, n, line_levels.data());
            std::string error;
            kept.clear();
            for (int i = 0; i < n && error.empty(); ++i) {
                const bool removed = t::BidiResolver::is_removed(classes[static_cast<std::size_t>(i)]);
                const std::string actual = removed ? "x" : std::to_string(line_levels[static_cast<std::size_t>(i)]);
                if (static_cast<std::size_t>(i) >= expected_levels.size() || actual != expected_levels[static_cast<std::size_t>(i)]) error = "level of " + std::to_string(i) + ": " + actual;
                if (!removed) kept.push_back(i);
            }
            if (error.empty()) {
                std::vector<std::uint8_t> kept_levels(kept.size());
                for (std::size_t i = 0; i < kept.size(); ++i) kept_levels[i] = line_levels[static_cast<std::size_t>(kept[i])];
                order.assign(kept.size(), 0);
                t::BidiResolver::reorder(kept_levels.data(), static_cast<int>(kept.size()), order.data());
                bool same = order.size() == expected_order.size();
                for (std::size_t i = 0; same && i < order.size(); ++i) same = kept[static_cast<std::size_t>(order[i])] == expected_order[i];
                if (!same) error = "order";
            }
            if (!error.empty()) { if (failures < 10) std::printf("    %s (dir %d) -> %s\n", std::string(line).c_str(), forced, error.c_str()); ++failures; }
        }
    }
    std::printf("    %zu cases, %zu failures\n", total, failures);
    JAGE_CHECK(total > 400000 && failures == 0);
}

JAGE_TEST(plural, an_exponent_past_the_limit_is_refused_without_building_its_zeros) {
    t::PluralOperands o;
    // operands with an exponent of 23 digits and one of nine digits
    JAGE_CHECK(!t::PluralOperands::parse("0e77636007222222222222222", o));
    JAGE_CHECK(!t::PluralOperands::parse("0e881813818", o));
    JAGE_CHECK(!t::PluralOperands::parse("8e1818988189", o));
    JAGE_CHECK(!t::PluralOperands::parse("0e1001", o));
    JAGE_CHECK(t::PluralOperands::parse("0e1000", o) && o.i == 0 && o.e == 1000);
    JAGE_CHECK(t::PluralOperands::parse("1.5e3", o) && o.i == 1500 && o.e == 3);
}

JAGE_TEST(plural, cldr_samples_select_their_own_category_for_every_locale) {
    JAGE_CHECK(std::string(t::cldr_version()) == "48" && std::string(t::samples::kCldrVersion) == "48");
    for (const char* code : {"de", "en", "it", "fr", "es", "zh-CN", "ja", "ko", "tr", "pl", "cs", "ru", "pt", "nl", "hu", "el"}) JAGE_CHECK(t::plural_resolve_locale(code) != "und");
    JAGE_CHECK(t::plural_resolve_locale("zh-CN") == "zh" && t::plural_resolve_locale("pt_pt") == "pt-PT" && t::plural_resolve_locale("pt-BR") == "pt" && t::plural_resolve_locale("de-AT") == "de" && t::plural_resolve_locale("xx-YY") == "und");
    JAGE_CHECK(t::plural_select("xx", 1) == t::PluralCategory::Other);
    JAGE_CHECK(t::plural_select("en", 1) == t::PluralCategory::One && t::plural_select("en", 2) == t::PluralCategory::Other);
    t::PluralOperands o;
    JAGE_CHECK(t::PluralOperands::parse("1.0", o) && o.i == 1 && o.v == 1 && o.w == 0 && t::plural_select("en", o) == t::PluralCategory::Other);
    JAGE_CHECK(t::PluralOperands::parse("1.2c3", o) && o.i == 1200 && o.e == 3);
    JAGE_CHECK(t::plural_select("ru", 21) == t::PluralCategory::One && t::plural_select("ru", 5) == t::PluralCategory::Many && t::plural_select("ar", 103) == t::PluralCategory::Few);
    JAGE_CHECK(t::plural_select_ordinal("en", 1) == t::PluralCategory::One && t::plural_select_ordinal("en", 2) == t::PluralCategory::Two && t::plural_select_ordinal("en", 3) == t::PluralCategory::Few && t::plural_select_ordinal("en", 11) == t::PluralCategory::Other);
    const std::vector<t::PluralCategory> ar = t::plural_categories("ar");
    JAGE_CHECK(ar.size() == 6 && ar.back() == t::PluralCategory::Other);
    // every sample of every locale, cardinal and ordinal: 83k+ cases
    std::size_t cases = 0, failures = 0;
    for (int ordinal = 0; ordinal < 2; ++ordinal) {
        const t::samples::SampleLocale* table = ordinal ? t::samples::kOrdinalSamples : t::samples::kCardinalSamples;
        const std::size_t count = ordinal ? t::samples::kOrdinalSampleCount : t::samples::kCardinalSampleCount;
        for (std::size_t li = 0; li < count; ++li) {
            for (const t::samples::Sample& s : table[li].samples) {
                if (s.category == nullptr) break;
                t::PluralCategory expected;
                (void)t::plural_parse_key(s.category, expected);
                for (const char* list : {s.integers, s.decimals}) {
                    for (std::string_view item : split(list, ',')) {
                        item = trim(item);
                        if (item.empty() || item == "..." || item == "…") continue;
                        std::vector<std::string> values;
                        const std::size_t tilde = item.find('~');
                        if (tilde == std::string_view::npos) values.emplace_back(item);
                        else {
                            // a range "2~16" or "0.1~0.9": step by the last digit's place
                            const std::string a(item.substr(0, tilde)), b(item.substr(tilde + 1));
                            const std::size_t dot = a.find('.');
                            const int decimals = dot == std::string::npos ? 0 : static_cast<int>(a.size() - dot - 1);
                            double step = 1; for (int d = 0; d < decimals; ++d) step /= 10;
                            const double lo = std::atof(a.c_str()), hi = std::atof(b.c_str());
                            char buf[32];
                            for (double v = lo; v <= hi + step / 2; v += step) { std::snprintf(buf, sizeof buf, "%.*f", decimals, v); values.emplace_back(buf); }
                        }
                        for (const std::string& v : values) {
                            t::PluralOperands op;
                            if (!t::PluralOperands::parse(v, op)) { ++failures; continue; }
                            ++cases;
                            const t::PluralCategory actual = ordinal ? t::plural_select_ordinal(table[li].locale, op) : t::plural_select(table[li].locale, op);
                            if (actual != expected) { if (failures < 10) std::printf("    %s %s %s: expected %s got %s\n", ordinal ? "ordinal" : "cardinal", table[li].locale, v.c_str(), s.category, std::string(t::plural_key(actual)).c_str()); ++failures; }
                        }
                    }
                }
            }
        }
    }
    std::printf("    %zu sample cases, %zu failures\n", cases, failures);
    JAGE_CHECK(cases > 15000 && failures == 0);
    // stored forms
    std::vector<t::PluralForm> forms = {{"=0", "none"}, {"one", "one apple"}, {"other", "{0} apples"}};
    std::string text;
    JAGE_CHECK(t::plural_forms_select(forms, "en", t::PluralOperands::from_integer(0), false, text) && text == "none");
    JAGE_CHECK(t::plural_forms_select(forms, "en", t::PluralOperands::from_integer(1), false, text) && text == "one apple");
    JAGE_CHECK(t::plural_forms_select(forms, "en", t::PluralOperands::from_integer(7), false, text) && text == "{0} apples");
    JAGE_CHECK(t::plural_forms_valid_key("few") && t::plural_forms_valid_key("=12") && !t::plural_forms_valid_key("Few") && !t::plural_forms_valid_key("=x"));
}

JAGE_TEST(language, codes_normalise_and_steam_maps_both_ways) {
    JAGE_CHECK(t::language_normalize("zh_cn") == "zh-CN" && t::language_normalize("ZH-hans-CN") == "zh-Hans-CN" && t::language_normalize("es-419") == "es-419" && t::language_normalize("de") == "de");
    JAGE_CHECK(t::language_equal("zh_cn", "zh-CN") && t::language_base("de-AT") == "de");
    JAGE_CHECK(t::language_is_right_to_left("ar-EG") && t::language_is_right_to_left("he") && t::language_is_right_to_left("ku-Arab-IQ") && !t::language_is_right_to_left("de"));
    JAGE_CHECK(t::language_has_joined_words("zh-TW") && t::language_has_joined_words("ja") && !t::language_has_joined_words("ko"));
    JAGE_CHECK(t::language_match_score("de", "de") == 3 && t::language_match_score("de-AT", "de") == 1 && t::language_match_score("zh-TW", "zh-CN") == 0 && t::language_match_score("zh-HK", "zh-TW") == 2 && t::language_match_score("de", "fr") == 0);
    JAGE_CHECK(t::steam_languages().size() == 31);
    JAGE_CHECK(t::steam_to_language_code("schinese") == "zh-CN" && t::steam_to_language_code("koreana") == "ko" && t::steam_to_language_code("brazilian") == "pt-BR" && t::steam_to_language_code("nope").empty());
    JAGE_CHECK(t::steam_to_api_code("zh-CN") == "schinese" && t::steam_to_api_code("zh-TW") == "tchinese" && t::steam_to_api_code("pt-BR") == "brazilian" && t::steam_to_api_code("pt") == "portuguese");
    JAGE_CHECK(t::steam_to_api_code("es-MX") == "latam" && t::steam_to_api_code("es-ES") == "spanish" && t::steam_to_api_code("es") == "spanish" && t::steam_to_api_code("nb") == "norwegian" && t::steam_to_api_code("xx").empty());
}

JAGE_TEST(parameters, placeholders_formats_and_plural_count) {
    t::Parameters p;
    p.set("PLAYER", std::string("Dana")).set("count", std::int64_t{3}).set("ratio", 0.5).add(std::int64_t{7});
    const std::vector<const t::Parameters*> none;
    JAGE_CHECK(t::parameter_apply("Hi {[PLAYER]}, {count} items, {0} and {ratio:%.2f} and {missing}", &p, none, nullptr, false) == "Hi Dana, 3 items, 7 and 0.50 and {missing}");
    JAGE_CHECK(t::parameter_apply("{[#count]} {#count}", &p, none, nullptr, false) == "3 3");
    JAGE_CHECK(t::parameter_apply("{[a{[PLAYER]}", &p, none, nullptr, false) == "{[aDana");
    const std::vector<std::string> names = t::parameter_referenced_names("{a} and {[b]} and {a} {c:%d}");
    JAGE_CHECK(names.size() == 3 && names[0] == "a" && names[1] == "b" && names[2] == "c");
    t::PluralCountScan scan;
    t::parameter_scan_plural_count("{ratio} {count} {PLAYER}", &p, none, false, scan);
    t::PluralOperands count;
    JAGE_CHECK(scan.count(count) && count.i == 3);  // the last integer parameter; decimals never
    t::PluralCountScan marked;
    t::parameter_scan_plural_count("{#ratio} {count}", &p, none, true, marked);
    JAGE_CHECK(marked.count(count) && count.i == 0 && count.v == 1);  // marker priority: 0.5
    t::Parameters g;
    g.set("GAME", std::string("JAGE"));
    const std::vector<const t::Parameters*> globals = {&g};
    JAGE_CHECK(t::parameter_apply("{GAME}: {PLAYER}", &p, globals, nullptr, false) == "JAGE: Dana");
    t::Parameters terms;
    terms.set("item", t::LocalizedTerm{"items/sword"});
    JAGE_CHECK(t::parameter_apply("You found {item}", &terms, none, [](std::string_view term) { return term == "items/sword" ? std::string("a sword") : std::string(); }, false) == "You found a sword");
}

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "jage/jobs/jobs.hpp"
#include "jage/text/localization.hpp"

JAGE_TEST(localization, sources_lookups_plurals_specialisations_fallbacks_and_files) {
    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    t::LanguageDefinition& ar = src->add_language("ar", "Arabic");
    ar.fallbacks = {"en"};
    (void)src->add_language("de-AT", "Deutsch (Osterreich)");
    t::TermDefinition& greet = src->define("ui/greeting");
    greet.description = "shown at start";
    (void)src->define("ui/apples");
    (void)src->define("ui/place");
    (void)src->define("ui/press");
    (void)src->define("ui/only_en");
    src->table("en")->entry("ui/greeting").value = "Hello {[PLAYER]}";
    src->table("de")->entry("ui/greeting").value = "Hallo {[PLAYER]}";
    t::TermEntry& apples = src->table("en")->entry("ui/apples");
    apples.value = "{count} apples";
    apples.plurals = {{"=0", "no apples"}, {"one", "one apple"}, {"other", "{count} apples"}};
    t::TermEntry& apples_de = src->table("de")->entry("ui/apples");
    apples_de.value = "{count} Apfel";
    apples_de.plurals = {{"one", "ein Apfel"}, {"other", "{count} Apfel"}};
    t::TermEntry& place = src->table("en")->entry("ui/place");
    place.value = "{count}th";
    place.ordinals = {{"one", "{count}st"}, {"two", "{count}nd"}, {"few", "{count}rd"}, {"other", "{count}th"}};
    t::TermEntry& press = src->table("en")->entry("ui/press");
    press.value = "Press a key";
    press.specializations = {{"Touch", "Tap the screen", {}, {}}, {"Controller", "Press A", {}, {}}};
    src->table("en")->entry("ui/only_en").value = "English only";
    t::LocalizationManager m;
    m.add_source(src);
    int changes = 0;
    (void)m.on_changed([&] { ++changes; });
    JAGE_CHECK(m.set_language("de") && m.current_language() == "de" && changes == 1);
    t::Parameters p;
    p.set("PLAYER", std::string("Dana"));
    JAGE_CHECK(m.localize("ui/greeting", p) == "Hallo Dana");
    JAGE_CHECK(m.localize("ui/only_en") == "English only");  // fallback to the base language
    JAGE_CHECK(m.localize("ui/nope") == "ui/nope");
    JAGE_CHECK(m.localize_plural("ui/apples", 1) == "ein Apfel" && m.localize_plural("ui/apples", 5) == "5 Apfel");
    JAGE_CHECK(m.set_language("en-US") && m.current_language() == "en");  // closest match
    JAGE_CHECK(m.localize_plural("ui/apples", 0) == "no apples" && m.localize_plural("ui/apples", 1) == "one apple" && m.localize_plural("ui/apples", 3) == "3 apples");
    // the I2 count rule: the last integer parameter drives the plural without an explicit count
    t::Parameters c;
    c.set("count", std::int64_t{1});
    JAGE_CHECK(m.localize("ui/apples", c) == "one apple");
    JAGE_CHECK(m.localize_ordinal("ui/place", 1) == "1st" && m.localize_ordinal("ui/place", 2) == "2nd" && m.localize_ordinal("ui/place", 3) == "3rd" && m.localize_ordinal("ui/place", 11) == "11th" && m.localize_ordinal("ui/place", 22) == "22nd");
    // specialisations: explicit, then the resolver
    t::LookupOptions o;
    o.specialization = "Touch";
    JAGE_CHECK(m.localize("ui/press", o) == "Tap the screen");
    m.specialization_resolver = [] { return std::string("Controller"); };
    JAGE_CHECK(m.localize("ui/press") == "Press A");
    m.specialization_resolver = nullptr;
    JAGE_CHECK(m.localize("ui/press") == "Press a key");
    // de-AT falls back to de through the same base, ar to its fallback chain, and rtl is known
    JAGE_CHECK(m.set_language("de-AT") && m.localize("ui/apples", c) == "ein Apfel");
    JAGE_CHECK(m.set_language("ar") && m.localize("ui/greeting", p) == "Hello Dana" && m.is_right_to_left());
    // languages and names, initial selection from the device and the preference
    JAGE_CHECK(m.languages().size() == 4 && m.language_names()[1] == "Deutsch");
    std::string saved;
    m.save_preference = [&](std::string_view s) { saved = std::string(s); };
    m.load_preference = [&] { return saved; };
    m.device_language = [] { return std::string("de_DE"); };
    saved.clear();
    m.select_initial_language();
    JAGE_CHECK(m.current_language() == "de" && saved == "de");
    saved = "ar";
    m.select_initial_language();
    JAGE_CHECK(m.current_language() == "ar");
    // files: save, load, byte-stable
    const jage::test::TempDir dir_tmp_1("loc", false);
    const std::string& dir = dir_tmp_1.path();
    std::string error;
    JAGE_CHECK(src->save(dir, error));
    t::LocalizationSource loaded;
    JAGE_CHECK(loaded.load(dir, error) && loaded.terms.size() == 5 && loaded.languages.size() == 4 && loaded.table("en")->find("ui/apples")->plurals.size() == 3 && loaded.table("en")->find("ui/press")->specializations.size() == 2);
    const jage::test::TempDir dir2_tmp("loc-2", false);
    const std::string& dir2 = dir2_tmp.path();
    JAGE_CHECK(loaded.save(dir2, error));
    std::string a, b;
    JAGE_CHECK(p::read_text(p::join(dir, "en.json"), a) && p::read_text(p::join(dir2, "en.json"), b) && a == b && !a.empty());
    JAGE_CHECK(p::read_text(p::join(dir, "source.json"), a) && p::read_text(p::join(dir2, "source.json"), b) && a == b);
    // rename moves every entry
    JAGE_CHECK(loaded.rename_term("ui/apples", "ui/fruit") && loaded.term("ui/apples") == nullptr && loaded.table("de")->find("ui/fruit") != nullptr && loaded.table("de")->find("ui/apples") == nullptr);
    JAGE_CHECK(!loaded.rename_term("ui/fruit", "ui/greeting"));
    (void)p::remove_directory(dir);
    (void)p::remove_directory(dir2);
}

// A line's clip follows the language's fallbacks like its text, and each keeps its own language; both survive the files and a rename.
JAGE_TEST(localization, a_voice_falls_back_by_itself_and_names_the_language_it_speaks) {
    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    for (const char* code : {"en", "de", "de-AT", "fr"}) (void)src->add_language(code);
    (void)src->define("names/mara");
    t::TermDefinition& greet = src->define("greet");
    greet.speaker = "names/mara";
    greet.voiced = true;
    (void)src->define("note");
    const auto put = [&](const char* code, const char* text, const char* clip) {
        t::TermEntry& e = src->table(code)->entry("greet");
        e.value = text;
        if (*clip != 0) e.voice = {clip, t::voice_text_hash(text)};
    };
    put("en", "Welcome.", "voice/en/greet.wav");
    put("de", "Willkommen.", "voice/de/greet.wav");
    put("de-AT", "Servus.", "");
    put("fr", "Bienvenue.", "");
    src->table("en")->entry("note").value = "Locked.";
    JAGE_CHECK(src->rename_term("names/mara", "names/captain"));
    const jage::test::TempDir dir("text-voices");
    std::string error;
    auto back = std::make_shared<t::LocalizationSource>();
    JAGE_CHECK(src->save(dir.path(), error) && back->load(dir.path(), error));
    JAGE_CHECK(back->term("greet")->voiced && back->term("greet")->speaker == "names/captain" && back->table("de")->find("greet")->voice.text == t::voice_text_hash("Willkommen."));
    t::LocalizationManager m;
    m.add_source(back);
    t::VoicedLine line;
    const auto said = [&](const char* code) { JAGE_CHECK(m.set_language(code) && m.voice("greet", line)); return line.clip + " " + line.spoken_language + " " + line.spoken + " " + line.shown_language + " " + line.shown; };
    JAGE_CHECK(said("de") == "voice/de/greet.wav de Willkommen. de Willkommen.");
    JAGE_CHECK(said("de-AT") == "voice/de/greet.wav de Willkommen. de-AT Servus.");
    JAGE_CHECK(said("fr") == "voice/en/greet.wav en Welcome. fr Bienvenue." && line.speaker == "names/captain" && line.term == "greet");
    JAGE_CHECK(!m.voice("note", line) && !m.voice("nobody", line));
}

JAGE_TEST(localization, parameter_names_are_every_form_of_the_term_in_the_current_language) {
    auto src = std::make_shared<t::LocalizationSource>();
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    (void)src->define("fleet/sold");
    t::TermEntry& en = src->table("en")->entry("fleet/sold");
    en.value = "{ship} sold for {gold}";
    en.plurals = {{"one", "{ship} sold for one coin"}, {"other", "{ship} sold for {#gold} coins"}};
    en.specializations = {{"Touch", "Tap: {ship} for {tip}", {}, {}}};
    src->table("de")->entry("fleet/sold").value = "{gold} fur {ship}";
    t::LocalizationManager m;
    m.add_source(src);
    JAGE_CHECK(m.set_language("en"));
    const std::vector<std::string> names = m.parameter_names("fleet/sold");
    JAGE_CHECK((names == std::vector<std::string>{"ship", "gold", "tip"}));
    JAGE_CHECK(m.set_language("de") && (m.parameter_names("fleet/sold") == std::vector<std::string>{"gold", "ship"}));
    JAGE_CHECK(m.parameter_names("fleet/none").empty());
}

// Names in the order a person expects: no case, numbers by value, umlauts beside their letter, a folder's content together.
JAGE_TEST(localization, asset_candidates_follow_priority_specialisation_and_fallbacks) {
    auto base = std::make_shared<t::LocalizationSource>();
    base->base_language = "en";
    (void)base->add_language("en", "English");
    auto& de = base->add_language("de", "German");
    de.fallbacks = {"en"};
    (void)base->add_language("fr", "French");
    (void)base->define("ui/banner", t::TermType::Image);
    base->table("en")->entry("ui/banner").value = "sprites/banner_en.png";
    base->table("de")->entry("ui/banner").value = "sprites/banner_de.png";
    base->table("de")->entry("ui/banner").specializations.push_back(t::SpecializedValue{"Touch", "sprites/banner_de_touch.png", {}, {}});

    auto override_src = std::make_shared<t::LocalizationSource>();
    override_src->name = "dlc";
    override_src->base_language = "en";
    (void)override_src->add_language("en", "English");
    (void)override_src->add_language("de", "German");
    (void)override_src->define("ui/banner", t::TermType::Image);
    override_src->table("de")->entry("ui/banner").value = "sprites/banner_dlc_de.png";

    t::LocalizationManager m;
    m.add_source(base, 0);
    JAGE_CHECK(m.set_language("de"));
    std::vector<t::LocalizedAssetCandidate> cands;
    JAGE_CHECK(m.asset_candidates("ui/banner", cands) && cands.size() == 2);
    JAGE_CHECK(cands[0].value == "sprites/banner_de.png" && !cands[0].fallback && cands[0].declared_type == t::TermType::Image);
    JAGE_CHECK(cands[1].value == "sprites/banner_en.png" && cands[1].fallback);

    t::LocalizedAssetCandidate touch;
    JAGE_CHECK(m.localize_asset("ui/banner", touch, "Touch") && touch.value == "sprites/banner_de_touch.png");

    // French has no entry -> falls back to base language en
    JAGE_CHECK(m.set_language("fr"));
    JAGE_CHECK(m.asset_candidates("ui/banner", cands) && cands.size() == 2 && cands[0].language == "en" && cands[0].fallback);

    // Higher-priority source overrides de and keeps lower-priority fallback behind it
    m.add_source(override_src, 10);
    JAGE_CHECK(m.set_language("de"));
    JAGE_CHECK(m.asset_candidates("ui/banner", cands) && cands.size() == 3 && cands[0].value == "sprites/banner_dlc_de.png");

    // Clearing sources empties lookups and bumps version
    const std::uint64_t before_clear = m.version();
    m.clear_sources();
    JAGE_CHECK(m.version() > before_clear && !m.asset_candidates("ui/banner", cands));
    JAGE_CHECK(!m.asset_candidates("", cands));
}

JAGE_TEST(natural, names_and_paths_sort_as_a_person_expects) {
    const auto sorted = [](std::vector<std::string> v, std::string (*key)(std::string_view)) {
        std::reverse(v.begin(), v.end());
        std::sort(v.begin(), v.end(), [&](const std::string& a, const std::string& b) { return key(a) < key(b); });
        return v;
    };
    const std::vector<std::string> names = {"\xC3\x84pfel.png", "apfelmus.png", "Auto.png", "Tree 2.fbx", "tree 10.fbx", "ui", "ui-old", "Zebra.png"};
    JAGE_CHECK(sorted(names, &t::natural_key) == names);
    const std::vector<std::string> paths = {"Art/a.png", "art/b.png", "lod/lod2.glb", "lod/lod010.glb", "ui/x.uss", "ui-old/a.uss", "ui.v2/a.uss"};
    const std::vector<std::string> got = sorted(paths, &t::natural_path_key);
    JAGE_CHECK(got.size() == paths.size() && std::find(got.begin(), got.end(), "ui/x.uss") + 1 == std::find(got.begin(), got.end(), "ui-old/a.uss"));
    JAGE_CHECK(std::find(got.begin(), got.end(), "lod/lod2.glb") + 1 == std::find(got.begin(), got.end(), "lod/lod010.glb"));
    JAGE_CHECK(t::fold_for_search("Stra\xC3\x9F" "e \xC3\x84PFEL") == "strasse apfel");
}

JAGE_TEST(parameters, term_placeholders_format_per_language) {
    auto src = std::make_shared<t::LocalizationSource>();
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    (void)src->define("fleet/gold");
    src->table("en")->entry("fleet/gold").value = "{gold:N0} gold, rate {r:%.2f}, {k:0.0} knots";
    src->table("de")->entry("fleet/gold").value = "{gold:N0} Gold, Kurs {r:%.2f}, {k:0.0} Knoten";
    t::LocalizationManager m;
    m.add_source(src);
    t::Parameters p;
    p.set("gold", std::int64_t{1234567}).set("r", 0.5).set("k", 1.5);
    JAGE_CHECK(m.set_language("de") && m.localize("fleet/gold", p) == "1.234.567 Gold, Kurs 0,50, 1,5 Knoten");
    JAGE_CHECK(m.set_language("en") && m.localize("fleet/gold", p) == "1,234,567 gold, rate 0.50, 1.5 knots");
}

JAGE_TEST(parameters, a_placeholder_prints_its_number_in_every_format) {
    const std::vector<const t::Parameters*> none;
    t::Parameters p;
    p.set("gold", std::int64_t{1234567}).set("k", 1.5).set("minus", -1.5).set("p", 12.3456).set("debt", std::int64_t{-5});
    p.set("max", INT64_MAX).set("min", INT64_MIN).set("u", 18446744073709551615.0).set("f", 2.675f).set("tenth", 0.1f).set("whole", 1234560.0f);
    const auto same = [&](std::string_view language, std::string_view text, std::string_view expected) {
        const std::string got = t::parameter_apply(text, &p, none, nullptr, false, language);
        if (got != expected) std::printf("    %.*s [%.*s] got \"%s\"\n", static_cast<int>(text.size()), text.data(), static_cast<int>(language.size()), language.data(), got.c_str());
        return got == expected;
    };
    JAGE_CHECK(same("de", "{k:%5.1f}|{gold:%d}|{gold:%x}|{k}|{k:C}", "  1,5|1234567|12d687|1,5|1,5"));
    JAGE_CHECK(same("de", "{k}|{minus}|{gold}|{debt}", "1,5|-1,5|1234567|-5"));
    JAGE_CHECK(same("sv", "{k}|{minus}|{gold}", "1,5|\xE2\x88\x92" "1,5|1234567"));
    // a 64-bit integer keeps every digit
    JAGE_CHECK(same("en", "{max:%d}|{max:%x}|{max:%.1f}", "9223372036854775807|7fffffffffffffff|9223372036854775807.0"));
    JAGE_CHECK(same("en", "{min:%i}|{min:%X}|{u:%d}|{u:%x}", "-9223372036854775808|8000000000000000|18446744073709551616|0"));
    JAGE_CHECK(same("en", "{minus:%d}|{minus:%x}|{k:%d}", "-1|ffffffffffffffff|1"));
    // a pattern without a digit place is no format of a term: the number stays
    JAGE_CHECK(same("de", "{gold:coins}|{gold:'0 #'}|{gold:\\0}|{gold:0 'coins'}", "1234567|1234567|1234567|1234567 coins"));
    // what follows a printf conversion is ignored, and no count of digits overflows
    JAGE_CHECK(same("de", "{p:%.1f%%}|{p:%.99999999999f}|{p:%99999999999d}", "12,3|12,3456|12,3456"));
    // a float rounds and prints on its own digits
    JAGE_CHECK(same("en", "{f:0.00}|{f:N2}|{f}|{tenth}|{whole}", "2.68|2.67|2.675|0.1|1234560"));
    t::PluralOperands count;
    JAGE_CHECK(t::parameter_number(t::ParameterValue(3.0f), count) && count.i == 3 && count.v == 0 && t::parameter_i2_integer(t::ParameterValue(3.0f), count) && !t::parameter_i2_integer(t::ParameterValue(3.5f), count));
}

namespace {
class PackedLocTree final : public p::MountedTree {
public:
    mutable std::mutex mutex;
    std::map<std::string, std::string, std::less<>> files;
    bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
        const std::lock_guard lock(mutex);
        const auto it = files.find(rel);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    }
    bool stat(std::string_view rel, p::FileInfo& out) const override {
        const std::lock_guard lock(mutex);
        out = p::FileInfo{};
        out.name = std::string(p::file_name(rel));
        if (const auto it = files.find(rel); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = rel.empty() ? std::string() : std::string(rel) + "/";
        for (const auto& [k, _] : files) if (k.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view rel, std::vector<p::FileInfo>& out) const override {
        const std::lock_guard lock(mutex);
        out.clear();
        const std::string prefix = rel.empty() ? std::string() : std::string(rel) + "/";
        for (const auto& [k, _] : files) {
            if (!k.starts_with(prefix)) continue;
            const std::string rest = k.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            p::FileInfo fi;
            fi.name = rest.substr(0, slash);
            fi.directory = slash != std::string::npos;
            if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
        }
        return true;
    }
};
}  // namespace

JAGE_TEST(localization, async_table_load_replaces_atomically_in_source_and_packed_games_preserving_priorities_specialisations_and_fallbacks) {
    jage::jobs::ScopedStart pool(2);
    // Source game with two prioritised sources, specialisations, and fallback chains.
    const jage::test::TempDir dir("loc-async-src");
    const std::string base_dir = p::join(dir.path(), "base");
    const std::string over_dir = p::join(dir.path(), "override");
    auto base_src = std::make_shared<t::LocalizationSource>();
    base_src->name = "base";
    base_src->base_language = "en";
    (void)base_src->add_language("en", "English");
    (void)base_src->add_language("de", "Deutsch");
    t::LanguageDefinition& de_at = base_src->add_language("de-AT", "Deutsch (Osterreich)");
    de_at.fallbacks = {"de", "en"};
    (void)base_src->define("ui/title");
    (void)base_src->define("ui/press");
    (void)base_src->define("ui/only_en");
    (void)base_src->define("ui/overridden");
    base_src->table("en")->entry("ui/title").value = "English Title";
    base_src->table("en")->entry("ui/only_en").value = "Fallback English";
    base_src->table("en")->entry("ui/overridden").value = "Base En";
    base_src->table("de")->entry("ui/title").value = "Alt Titel";
    base_src->table("de")->entry("ui/overridden").value = "Base De";
    t::TermEntry& press_old = base_src->table("de")->entry("ui/press");
    press_old.value = "Taste druecken";
    press_old.specializations = {{"Touch", "Tippen", {}, {}}};
    std::string err;
    JAGE_CHECK(base_src->save(base_dir, err));

    auto over_src = std::make_shared<t::LocalizationSource>();
    over_src->name = "override";
    over_src->base_language = "en";
    (void)over_src->add_language("en", "English");
    (void)over_src->add_language("de", "Deutsch");
    (void)over_src->define("ui/overridden");
    over_src->table("en")->entry("ui/overridden").value = "Override En";
    over_src->table("de")->entry("ui/overridden").value = "Override De";
    JAGE_CHECK(over_src->save(over_dir, err));

    auto loaded_base = std::make_shared<t::LocalizationSource>();
    auto loaded_over = std::make_shared<t::LocalizationSource>();
    JAGE_CHECK(loaded_base->load(base_dir, err) && loaded_over->load(over_dir, err));

    t::LocalizationManager mgr;
    mgr.add_source(loaded_base, 0);
    mgr.add_source(loaded_over, 10);
    mgr.specialization_resolver = [] { return std::string("Controller"); };
    JAGE_CHECK(mgr.set_language("en"));

    // Write an updated de.json for base_src on disk while current language ("en") stays active and usable.
    t::LanguageTable de_v2;
    de_v2.set_code("de");
    de_v2.entry("ui/title").value = "Neu Titel";
    de_v2.entry("ui/overridden").value = "Base De V2";
    t::TermEntry& press_v2 = de_v2.entry("ui/press");
    press_v2.value = "Taste neu";
    press_v2.specializations = {{"Touch", "Tippen neu", {}, {}}, {"Controller", "A druecken", {}, {}}};
    JAGE_CHECK(p::write_text(p::join(base_dir, "de.json"), jage::core::json::write(de_v2.to_json()) + "\n"));

    int changes = 0;
    const std::uint64_t listener_id = mgr.on_changed([&] { ++changes; });
    const std::uint64_t version_before = mgr.version();
    const auto load_start = std::chrono::steady_clock::now();
    const std::uint64_t req = mgr.load_language_table_async("de", loaded_base);
    JAGE_CHECK(req != 0);
    // Current language remains usable while the off-frame load runs.
    JAGE_CHECK(mgr.current_language() == "en" && mgr.localize("ui/title") == "English Title");

    t::TableLoadResult res;
    JAGE_CHECK(mgr.wait_table_load(req, res));
    const auto load_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - load_start).count();
    JAGE_CHECK(res.status == t::TableLoadStatus::Ready && res.applied && res.language == "de" && res.error.empty());
    JAGE_CHECK(changes == 1 && mgr.version() == version_before + 1);
    mgr.forget_table_load(req);

    // Select de and de-AT: verify atomic replacement, priority, specialisation and fallback preservation.
    JAGE_CHECK(mgr.set_language("de"));
    JAGE_CHECK(mgr.localize("ui/title") == "Neu Titel");
    JAGE_CHECK(mgr.localize("ui/press") == "A druecken");
    t::LookupOptions touch_opt;
    touch_opt.specialization = "Touch";
    JAGE_CHECK(mgr.localize("ui/press", touch_opt) == "Tippen neu");
    JAGE_CHECK(mgr.localize("ui/overridden") == "Override De");  // higher-priority source still wins
    JAGE_CHECK(mgr.localize("ui/only_en") == "Fallback English");  // fallback to base_language preserved
    JAGE_CHECK(mgr.set_language("de-AT"));
    JAGE_CHECK(mgr.localize("ui/title") == "Neu Titel");  // de-AT fallback chain to updated de preserved
    mgr.remove_changed(listener_id);

    // Packed game (MountedTree): replace active language off-frame while it remains usable.
    const jage::test::TempDir packed_tmp("loc-async-packed", false);
    const std::string packed_root = p::normalize(packed_tmp.child("game"));
    auto tree = std::make_shared<PackedLocTree>();
    tree->files["localization/source.json"] = R"({"format":"jage-localization","version":1,"name":"packed","base_language":"en","languages":[{"code":"en","name":"English"},{"code":"fr","name":"French","fallbacks":["en"]}],"terms":{"Greet":{"type":"text"},"OnlyEn":{"type":"text"}}})";
    tree->files["localization/en.json"] = R"({"format":"jage-language","version":1,"code":"en","terms":{"Greet":{"value":"Hello"},"OnlyEn":{"value":"Only English"}}})";
    tree->files["localization/fr.json"] = R"({"format":"jage-language","version":1,"code":"fr","terms":{"Greet":{"value":"Bonjour v1"}}})";
    p::mount(packed_root, tree);

    auto packed_src = std::make_shared<t::LocalizationSource>();
    JAGE_CHECK(packed_src->load(p::join(packed_root, "localization"), err));
    t::LocalizationManager packed_mgr;
    packed_mgr.add_source(packed_src);
    JAGE_CHECK(packed_mgr.set_language("fr") && packed_mgr.localize("Greet") == "Bonjour v1");
    {
        const std::lock_guard lock(tree->mutex);
        tree->files["localization/fr.json"] = R"({"format":"jage-language","version":1,"code":"fr","terms":{"Greet":{"value":"Bonjour v2"}}})";
    }
    int packed_changes = 0;
    (void)packed_mgr.on_changed([&] { ++packed_changes; });
    const std::uint64_t packed_req = packed_mgr.load_language_table_async("fr");
    JAGE_CHECK(packed_req != 0);
    t::TableLoadResult packed_res;
    JAGE_CHECK(packed_mgr.wait_table_load(packed_req, packed_res) && packed_res.status == t::TableLoadStatus::Ready && packed_res.applied);
    JAGE_CHECK(packed_changes == 1 && packed_mgr.localize("Greet") == "Bonjour v2" && packed_mgr.localize("OnlyEn") == "Only English");
    p::unmount(packed_root);

    std::printf("    async single-language table load + atomic replace: %lld us\n", static_cast<long long>(load_us));
}

JAGE_TEST(localization, async_table_load_handles_malformed_files_cancellation_and_stale_out_of_order_completion) {
    jage::jobs::ScopedStart pool(5);
    const jage::test::TempDir dir("loc-async-edge");
    auto src = std::make_shared<t::LocalizationSource>();
    src->name = "main";
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    (void)src->define("Title");
    src->table("en")->entry("Title").value = "English";
    src->table("de")->entry("Title").value = "Initial De";
    std::string err;
    JAGE_CHECK(src->save(dir.path(), err));
    auto loaded = std::make_shared<t::LocalizationSource>();
    JAGE_CHECK(loaded->load(dir.path(), err));

    t::LocalizationManager mgr;
    mgr.add_source(loaded);
    JAGE_CHECK(mgr.set_language("de"));
    int changes = 0;
    (void)mgr.on_changed([&] { ++changes; });

    // Malformed JSON, wrong format, non-object terms, and mismatched code must all fail cleanly without touching active table.
    const std::string bad_json = p::join(dir.path(), "bad.json");
    const std::string bad_fmt = p::join(dir.path(), "bad_fmt.json");
    const std::string bad_terms = p::join(dir.path(), "bad_terms.json");
    const std::string bad_code = p::join(dir.path(), "bad_code.json");
    JAGE_CHECK(p::write_text(bad_json, "{not valid json"));
    JAGE_CHECK(p::write_text(bad_fmt, R"({"format":"other","code":"de","terms":{}})"));
    JAGE_CHECK(p::write_text(bad_terms, R"({"format":"jage-language","code":"de","terms":"oops"})"));
    JAGE_CHECK(p::write_text(bad_code, R"({"format":"jage-language","code":"fr","terms":{"Title":{"value":"Wrong"}}})"));
    for (const std::string& path : {bad_json, bad_fmt, bad_terms, bad_code, p::join(dir.path(), "missing.json")}) {
        const std::uint64_t r = mgr.load_language_table_async("de", loaded, path);
        t::TableLoadResult out;
        JAGE_CHECK(r != 0 && !mgr.wait_table_load(r, out) && out.status == t::TableLoadStatus::Failed && !out.applied && !out.error.empty());
        JAGE_CHECK(mgr.localize("Title") == "Initial De" && changes == 0);
        mgr.forget_table_load(r);
    }

    // Cancellation before commit leaves the active table intact and emits no notification.
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool gate_entered = false, gate_release = false;
    const std::uint64_t cancel_req = mgr.load_language_table_async("de", loaded, [&](t::LanguageTable& out, std::string&) {
        std::unique_lock lock(gate_mu);
        gate_entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&] { return gate_release; });
        out.entry("Title").value = "Cancelled Value";
        return true;
    });
    {
        std::unique_lock lock(gate_mu);
        gate_cv.wait(lock, [&] { return gate_entered; });
    }
    JAGE_CHECK(mgr.table_load_status(cancel_req).status == t::TableLoadStatus::Pending);
    JAGE_CHECK(mgr.cancel_table_load(cancel_req));
    {
        const std::lock_guard lock(gate_mu);
        gate_release = true;
        gate_cv.notify_all();
    }
    t::TableLoadResult cancel_res;
    JAGE_CHECK(!mgr.wait_table_load(cancel_req, cancel_res) && cancel_res.status == t::TableLoadStatus::Cancelled && !cancel_res.applied);
    JAGE_CHECK(mgr.localize("Title") == "Initial De" && changes == 0);
    mgr.forget_table_load(cancel_req);

    // Deterministic out-of-order completion: older request 1 blocks until newer request 2 commits, then finishes last.
    bool slow_entered = false, slow_release = false;
    const std::uint64_t old_req = mgr.load_language_table_async("de", loaded, [&](t::LanguageTable& out, std::string&) {
        std::unique_lock lock(gate_mu);
        slow_entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&] { return slow_release; });
        out.entry("Title").value = "Stale Request 1";
        return true;
    });
    {
        std::unique_lock lock(gate_mu);
        gate_cv.wait(lock, [&] { return slow_entered; });
    }
    const std::uint64_t new_req = mgr.load_language_table_async("de", loaded, [](t::LanguageTable& out, std::string&) {
        out.entry("Title").value = "Fresh Request 2";
        return true;
    });
    t::TableLoadResult new_res;
    JAGE_CHECK(mgr.wait_table_load(new_req, new_res) && new_res.status == t::TableLoadStatus::Ready && new_res.applied);
    JAGE_CHECK(mgr.localize("Title") == "Fresh Request 2" && changes == 1);
    {
        const std::lock_guard lock(gate_mu);
        slow_release = true;
        gate_cv.notify_all();
    }
    t::TableLoadResult old_res;
    JAGE_CHECK(!mgr.wait_table_load(old_req, old_res) && old_res.status == t::TableLoadStatus::Cancelled && !old_res.applied);
    JAGE_CHECK(mgr.localize("Title") == "Fresh Request 2" && changes == 1);
    mgr.forget_table_load(old_req);
    mgr.forget_table_load(new_req);

    // Destroying LocalizationManager while an async job is still blocked in flight is safe (no UAF/deadlock).
    std::mutex dtor_mu;
    std::condition_variable dtor_cv;
    bool dtor_entered = false, dtor_release = false, dtor_finished = false;
    {
        t::LocalizationManager transient;
        transient.add_source(loaded);
        const std::uint64_t r = transient.load_language_table_async("de", loaded, [&](t::LanguageTable& out, std::string&) {
            std::unique_lock lock(dtor_mu);
            dtor_entered = true;
            dtor_cv.notify_all();
            dtor_cv.wait(lock, [&] { return dtor_release; });
            out.entry("Title").value = "After Destroy";
            dtor_finished = true;
            dtor_cv.notify_all();
            return true;
        });
        JAGE_CHECK(r != 0);
        std::unique_lock lock(dtor_mu);
        dtor_cv.wait(lock, [&] { return dtor_entered; });
    }
    {
        std::unique_lock lock(dtor_mu);
        dtor_release = true;
        dtor_cv.notify_all();
        const jage::core::LoadWait held("waiting for the cancelled test loader");
        dtor_cv.wait(lock, [&] { return dtor_finished; });
    }
    JAGE_CHECK(mgr.localize("Title") == "Fresh Request 2");
}

JAGE_TEST(localization, source_save_preserves_written_language_code_for_underscore_and_mixed_case_files) {
    const jage::test::TempDir dir("loc-written-code");
    JAGE_CHECK(p::write_text(dir.child("source.json"),
        R"json({"format":"jage-localization","version":1,"name":"main","base_language":"en_US","languages":[{"code":"en_US","name":"English (US)"},{"code":"pt-br","name":"Portuguese (BR)"}],"terms":{"Greet":{"type":"text"}}})json"));
    JAGE_CHECK(p::write_text(dir.child("en_US.json"),
        R"({"format":"jage-language","version":1,"code":"en_US","terms":{"Greet":{"value":"Old US"}}})"));
    JAGE_CHECK(p::write_text(dir.child("pt-br.json"),
        R"({"format":"jage-language","version":1,"code":"pt-br","terms":{"Greet":{"value":"Antigo BR"}}})"));

    t::LocalizationSource src;
    std::string err;
    JAGE_CHECK(src.load(dir.path(), err));
    JAGE_CHECK(src.table("en_US") != nullptr && src.table("en_US")->find("Greet") != nullptr && src.table("en_US")->find("Greet")->value == "Old US");
    JAGE_CHECK(src.table("pt-br") != nullptr && src.table("pt-br")->find("Greet") != nullptr && src.table("pt-br")->find("Greet")->value == "Antigo BR");

    src.table("en_US")->entry("Greet").value = "Edited US";
    src.table("pt-br")->entry("Greet").value = "Editado BR";
    JAGE_CHECK(src.save(dir.path(), err));
    JAGE_CHECK(p::exists(dir.child("en_US.json")) && !p::exists(dir.child("en-US.json")));

    t::LocalizationSource reloaded;
    JAGE_CHECK(reloaded.load(dir.path(), err));
    JAGE_CHECK(reloaded.table("en_US") != nullptr && reloaded.table("en_US")->find("Greet") != nullptr && reloaded.table("en_US")->find("Greet")->value == "Edited US");
    JAGE_CHECK(reloaded.table("pt-br") != nullptr && reloaded.table("pt-br")->find("Greet") != nullptr && reloaded.table("pt-br")->find("Greet")->value == "Editado BR");
}

JAGE_TEST(localization, table_load_ids_are_process_monotonic_and_blocking_waits_record_frame_load_waits) {
    JAGE_CHECK(!jage::jobs::started());
    auto src = std::make_shared<t::LocalizationSource>();
    src->name = "main";
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    (void)src->define("Title");
    src->table("de")->entry("Title").value = "Initial";

    t::LocalizationManager first;
    first.add_source(src);
    t::LocalizationManager second;
    second.add_source(src);

    // Separate managers produce strictly increasing, never-reused request ids.
    const std::uint64_t id1 = first.load_language_table_async("de", src, [](t::LanguageTable& out, std::string&) {
        out.entry("Title").value = "First";
        return true;
    });
    const std::uint64_t id2 = second.load_language_table_async("de", src, [](t::LanguageTable& out, std::string&) {
        out.entry("Title").value = "Second";
        return true;
    });
    JAGE_CHECK(id1 != 0 && id2 > id1);

    // wait_table_load on a FrameThread records a LoadWait.
    jage::core::reset_frame_load_waits();
    t::TableLoadResult res1;
    {
        const jage::core::FrameThread frame("loc-wait-test");
        JAGE_CHECK(first.wait_table_load(id1, res1) && res1.status == t::TableLoadStatus::Ready);
    }
    JAGE_CHECK(jage::core::frame_load_waits().count >= 1);
    first.forget_table_load(id1);

    // forget_table_load joining a fallback thread on a FrameThread records a LoadWait.
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("loc-forget-test");
        second.forget_table_load(id2);
    }
    JAGE_CHECK(jage::core::frame_load_waits().count >= 1);

    // drain_cancelled_table_loads records Cancelled with the given reason for pending requests.
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false, release = false;
    const std::uint64_t id3 = first.load_language_table_async("de", src, [&](t::LanguageTable& out, std::string&) {
        std::unique_lock l(mu);
        entered = true;
        cv.notify_all();
        cv.wait(l, [&] { return release; });
        out.entry("Title").value = "Drained";
        return true;
    });
    JAGE_CHECK(id3 > id2);
    {
        std::unique_lock l(mu);
        cv.wait(l, [&] { return entered; });
        release = true;
        cv.notify_all();
    }
    const std::vector<t::TableLoadResult> drained = first.drain_cancelled_table_loads("reloaded");
    JAGE_CHECK(drained.size() == 1 && drained[0].id == id3 && drained[0].status == t::TableLoadStatus::Cancelled && drained[0].error == "reloaded");
}

JAGE_TEST(localization, table_load_status_does_not_read_error_before_settled_and_drain_does_not_mutate_running_job) {
    auto src = std::make_shared<t::LocalizationSource>();
    src->name = "main";
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    (void)src->define("Title");

    t::LocalizationManager mgr;
    mgr.add_source(src);

    // Worker fails and writes its error, but poll_table_loads has not settled it yet.
    std::mutex mu;
    std::condition_variable cv;
    bool finished_work = false;
    const std::uint64_t fail_id = mgr.load_language_table_async("de", src, [&](t::LanguageTable&, std::string& err) {
        err = "missing table file";
        {
            std::lock_guard l(mu);
            finished_work = true;
        }
        cv.notify_all();
        return false;
    });
    JAGE_CHECK(fail_id != 0);
    {
        std::unique_lock l(mu);
        JAGE_CHECK(cv.wait_for(l, std::chrono::seconds(5), [&] { return finished_work; }));
    }
    // Give the worker a moment to finish writing job->error before poll_table_loads().
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const t::TableLoadResult before_poll = mgr.table_load_status(fail_id);
    JAGE_CHECK(before_poll.status == t::TableLoadStatus::Pending && before_poll.error.empty());

    (void)mgr.poll_table_loads();
    const t::TableLoadResult after_poll = mgr.table_load_status(fail_id);
    JAGE_CHECK(after_poll.status == t::TableLoadStatus::Failed && after_poll.error == "missing table file");
    mgr.forget_table_load(fail_id);

    // Draining a running failing load on the job pool reports the drain reason without mutating the running job.
    const bool jobs_were_started = jage::jobs::started();
    if (!jobs_were_started) jage::jobs::start(2);
    struct Gate {
        std::mutex mu;
        std::condition_variable cv;
        bool entered = false, release = false, done = false;
    };
    auto gate = std::make_shared<Gate>();
    const std::uint64_t drain_id = mgr.load_language_table_async("de", src, [gate](t::LanguageTable&, std::string& err) {
        {
            std::unique_lock l(gate->mu);
            gate->entered = true;
            gate->cv.notify_all();
            gate->cv.wait(l, [&] { return gate->release; });
        }
        err = "late disk error";
        {
            std::lock_guard l(gate->mu);
            gate->done = true;
        }
        gate->cv.notify_all();
        return false;
    });
    JAGE_CHECK(drain_id != 0);
    {
        std::unique_lock l(gate->mu);
        JAGE_CHECK(gate->cv.wait_for(l, std::chrono::seconds(5), [&] { return gate->entered; }));
    }
    const std::vector<t::TableLoadResult> drained = mgr.drain_cancelled_table_loads("reloaded");
    {
        std::lock_guard l(gate->mu);
        gate->release = true;
    }
    gate->cv.notify_all();
    {
        std::unique_lock l(gate->mu);
        JAGE_CHECK(gate->cv.wait_for(l, std::chrono::seconds(5), [&] { return gate->done; }));
    }
    if (!jobs_were_started) jage::jobs::stop();
    JAGE_CHECK(drained.size() == 1 && drained[0].id == drain_id && drained[0].status == t::TableLoadStatus::Cancelled && drained[0].error == "reloaded");
}
