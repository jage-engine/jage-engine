#include <chrono>
#include <cfloat>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/text/format.hpp"

namespace t = jage::text;

namespace {

std::string num(std::string_view language, std::int64_t v, std::string_view f) {
    std::string out;
    return t::format_number(language, v, f, out) ? out : "<refused>";
}
std::string num(std::string_view language, std::uint64_t v, std::string_view f) {
    std::string out;
    return t::format_number(language, v, f, out) ? out : "<refused>";
}
std::string num(std::string_view language, double v, std::string_view f) {
    std::string out;
    return t::format_number(language, v, f, out) ? out : "<refused>";
}
std::string num(std::string_view language, float v, std::string_view f) {
    std::string out;
    return t::format_number(language, v, f, out) ? out : "<refused>";
}
std::string date(std::string_view language, t::CivilTime when, std::string_view f) {
    std::string out;
    return t::format_date(language, when, f, out) ? out : "<refused>";
}
// Prints both sides of a failed comparison, so a differing value is named in the log.
bool same(const std::string& actual, std::string_view expected) {
    if (actual == expected) return true;
    std::printf("    got \"%s\", .NET 10 prints \"%.*s\"\n", actual.c_str(), static_cast<int>(expected.size()), expected.data());
    return false;
}

constexpr t::CivilTime kGameDay{1650, 3, 1, 8, 54, 7};
constexpr t::CivilTime kClanDay{2026, 3, 1, 8, 54, 0};
constexpr std::uint64_t kPinnedTableDigest = 0xc69fc75f72ba8bafULL;

}  // namespace

JAGE_TEST(format, n0_groups_as_the_language_does) {
    JAGE_CHECK(same(num("de", std::int64_t{1234567}, "N0"), "1.234.567"));
    JAGE_CHECK(same(num("en", std::int64_t{1234567}, "N0"), "1,234,567"));
    JAGE_CHECK(same(num("fr", std::int64_t{1234567}, "N0"), "1 234 567"));
    JAGE_CHECK(same(num("pl", 1234567.0, "N0"), "1 234 567"));
}

JAGE_TEST(format, grouping_ignores_minimum_grouping_digits) {
    JAGE_CHECK(same(num("es", std::int64_t{1234}, "N0"), "1.234"));
    JAGE_CHECK(same(num("pl", std::int64_t{1234}, "N0"), "1 234"));
}

JAGE_TEST(format, decimals_take_the_language_separator) {
    JAGE_CHECK(same(num("de", 1.5, "0.0"), "1,5"));
    JAGE_CHECK(same(num("de", 1234.5, "N1"), "1.234,5"));
    JAGE_CHECK(same(num("de", 1.5, "N"), "1,500"));            // CLDR rows: three decimals
    JAGE_CHECK(same(num("", 1234.5, "N"), "1,234.50"));       // invariant: two
    JAGE_CHECK(same(num("", std::int64_t{-1234}, "N1"), "-1,234.0"));
    JAGE_CHECK(same(num("", std::int64_t{1234}, "F"), "1234.00"));
}

JAGE_TEST(format, optional_digits) {
    JAGE_CHECK(same(num("", 2.0, "0.#"), "2"));
    JAGE_CHECK(same(num("de", 0.75, "0.#"), "0,8"));
    JAGE_CHECK(same(num("", 1.234e-5, "0.000##"), "0.00001"));
}

JAGE_TEST(format, standard_formats_round_ties_to_even) {
    JAGE_CHECK(same(num("", 2.5, "N0"), "2") && same(num("", 3.5, "N0"), "4") && same(num("", 1.5, "F0"), "2") && same(num("", 0.5, "N0"), "0"));
    JAGE_CHECK(same(num("", 0.125, "N2"), "0.12") && same(num("", 2.675, "N2"), "2.67") && same(num("", 123456789.125, "N2"), "123,456,789.12"));
    JAGE_CHECK(same(num("", 0.1, "F20"), "0.10000000000000000555"));
    JAGE_CHECK(same(num("", 1e20, "N0"), "100,000,000,000,000,000,000"));
}

JAGE_TEST(format, custom_formats_round_fifteen_digits_half_up) {
    struct Edge { double value; std::string_view format, dotnet; };
    constexpr Edge edges[] = {
        {0.5, "0", "1"}, {1.5, "0", "2"}, {2.5, "0", "3"}, {1.25, "0.#", "1.3"}, {0.25, "0.#", "0.3"}, {2.675, "0.#", "2.7"},
        {2.675, "0.00", "2.68"}, {0.125, "0.00", "0.13"}, {0.05, "0.0", "0.1"}, {123456789.125, "0.00", "123456789.13"},
        {123456789.125, "0", "123456789"}, {0.1 + 0.2, "0.00", "0.30"}, {1e21, "0", "1000000000000000000000"}, {1.234e-5, "0", "0"},
        {1e21, "#,##0.0", "1,000,000,000,000,000,000,000.0"}, {1234.5, "#,##0.###", "1,234.5"},
    };
    for (const Edge& e : edges) JAGE_CHECK(same(num("", e.value, e.format), e.dotnet));
}

JAGE_TEST(format, floats_round_on_seven_digits) {
    JAGE_CHECK(same(num("", 2.675f, "0.00"), "2.68") && same(num("", static_cast<double>(2.675f), "0.00"), "2.67"));
    JAGE_CHECK(same(num("", 2.675f, "N2"), "2.67") && same(num("", 2.5f, "0"), "3") && same(num("", 2.5f, "N0"), "2") && same(num("", 1.25f, "0.#"), "1.3"));
    JAGE_CHECK(same(num("", 0.1f, ""), "0.1") && same(num("", static_cast<double>(0.1f), ""), "0.10000000149011612") && same(num("", 1e15f, ""), "1E+15"));
}

JAGE_TEST(format, sections) {
    JAGE_CHECK(same(num("", std::int64_t{3}, "+0;-0"), "+3") && same(num("", std::int64_t{-3}, "+0;-0"), "-3") && same(num("", std::int64_t{0}, "+0;-0"), "+0"));
    JAGE_CHECK(same(num("", -1234.5, "0;(0)"), "(1235)") && same(num("", 0.4, "0;(0);zero"), "zero") && same(num("", std::int64_t{0}, "0;(0);zero"), "zero"));
    JAGE_CHECK(same(num("", -0.04, "0.0;"), "-0.0") && same(num("", -1234.5, ";x"), "x") && same(num("", -1234.5, ";;"), "-") && same(num("", -0.001, "0.#;-0.#;nil"), "nil"));
    JAGE_CHECK(same(num("", std::numeric_limits<std::int64_t>::min(), "0;(0)"), "(9223372036854775808)"));
}

JAGE_TEST(format, a_rounded_negative_zero_keeps_the_sign) {
    JAGE_CHECK(same(num("de", -0.04, "0.0"), "-0,0") && same(num("", -0.4, "N0"), "-0") && same(num("", -0.0, ""), "-0") && same(num("", -0.0, "F2"), "-0.00"));
    JAGE_CHECK(same(num("", -0.4, "#"), "") && same(num("", -0.4, "#' u'"), "- u") && same(num("", -0.4, "#.##"), "-.4") && same(num("", -0.001, "#.##"), ""));
    JAGE_CHECK(same(num("", -0.4, "+0;-0"), "-+0") && same(num("", -0.0, "+0;-0"), "-+0"));
    JAGE_CHECK(same(num("", std::int64_t{-5}, "#,##0,"), "0") && same(num("", -7.0, "#,##0,"), "-0"));
}

JAGE_TEST(format, general_form) {
    JAGE_CHECK(same(num("", std::int64_t{-42}, ""), "-42") && same(num("de", 1.5, ""), "1,5") && same(num("", 1.5, "G"), "1.5"));
    JAGE_CHECK(same(num("", 0.1 + 0.2, ""), "0.30000000000000004") && same(num("", 1e16, ""), "10000000000000000") && same(num("", 1e17, ""), "1E+17"));
    JAGE_CHECK(same(num("", 1e-5, ""), "1E-05") && same(num("", 1.5e-5, ""), "1.5E-05") && same(num("", 0.0001, ""), "0.0001") && same(num("", -60.0, ""), "-60"));
    JAGE_CHECK(same(num("", 5e-324, ""), "5E-324") && same(num("", DBL_MAX, ""), "1.7976931348623157E+308") && same(num("fi", -1e-5, ""), "−1E−05"));
}

JAGE_TEST(format, int64_extremes) {
    JAGE_CHECK(same(num("en", std::numeric_limits<std::int64_t>::min(), "N0"), "-9,223,372,036,854,775,808"));
    JAGE_CHECK(same(num("", std::numeric_limits<std::int64_t>::min(), ""), "-9223372036854775808"));
    JAGE_CHECK(same(num("", std::numeric_limits<std::int64_t>::max(), "#,#"), "9,223,372,036,854,775,807"));
}

JAGE_TEST(format, unsigned_integers_keep_every_digit) {
    constexpr std::uint64_t past_float = 16777217, past_signed = 9223372036854775809u, most = 18446744073709551615u;
    JAGE_CHECK(same(num("de", past_float, "N0"), "16.777.217") && same(num("en", past_signed, "N0"), "9,223,372,036,854,775,809") && same(num("", most, ""), "18446744073709551615"));
    JAGE_CHECK(same(num("", most, "#,0.0"), "18,446,744,073,709,551,615.0") && same(num("", most, "F2"), "18446744073709551615.00") && same(num("", std::uint64_t{0}, "0;-0;zero"), "zero"));
}

JAGE_TEST(format, nan_and_infinity) {
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    JAGE_CHECK(same(num("", nan, "0.0"), "NaN") && same(num("", inf, "N"), "Infinity") && same(num("", -inf, "N0"), "-Infinity"));
    JAGE_CHECK(same(num("de", -inf, "0"), "-∞") && same(num("ru", nan, ""), "не число"));
}

JAGE_TEST(format, scaling_percent_and_literals) {
    JAGE_CHECK(same(num("", 1234.5, "#,##0,"), "1") && same(num("", -0.001, "0.0%"), "-0.1%") && same(num("", 0.123, "0‰"), "123‰"));
    JAGE_CHECK(same(num("", 1234.5, "'x'0\\#"), "x1235#") && same(num("", 12.0, "0 EUR"), "12 EUR") && same(num("", std::int64_t{7}, "0,0"), "07"));
    JAGE_CHECK(same(num("", -7.0, "00.00"), "-07.00") && same(num("", 0.0, "#,#"), "") && same(num("", -7.0, "[0]"), "-[7]") && same(num("", 0.123, "\"q\"0"), "q0"));
}

JAGE_TEST(format, refused_number_formats) {
    for (const std::string_view f : {"C", "P", "E3", "D", "X", "G5", "R", "0.0E+0", "N21", "N1234"}) JAGE_CHECK(same(num("", 1.5, f), "<refused>"));
    JAGE_CHECK(same(num("", std::int64_t{5}, "D3"), "<refused>"));
    char small[4];
    const t::FormatResult r = t::format_number(t::language_format("en"), std::int64_t{1234567}, "N0", std::span<char>(small));
    JAGE_CHECK(r.error == t::FormatError::TooSmall && r.length == 9);
    std::size_t warnings = 0;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) ++*static_cast<std::size_t*>(user); }, &warnings);
    const bool first = t::report_refused_format("0.0E+0 (test)", "text.format");
    const bool again = t::report_refused_format("0.0E+0 (test)", "text.format");
    jage::core::set_diagnostic_sink(host, host_user);
    JAGE_CHECK(first && !again && warnings == 1);
}

JAGE_TEST(format, only_the_first_refused_formats_are_reported) {
    std::size_t warnings = 0;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) ++*static_cast<std::size_t*>(user); }, &warnings);
    for (int round = 0; round < 2; ++round)
        for (int i = 0; i < 300; ++i) (void)t::report_refused_format("0.0E+0 flood " + std::to_string(i), "text.format");
    jage::core::set_diagnostic_sink(host, host_user);
    JAGE_CHECK(warnings > 200 && warnings <= 256);
}

JAGE_TEST(format, closest_language_else_invariant) {
    JAGE_CHECK(t::language_format("de-AT").code == "de" && t::language_format("de_DE").code == "de" && t::language_format("zh-TW").code == "zh-TW");
    JAGE_CHECK(t::language_format("zh-Hant").code == "zh-TW" && t::language_format("zh-Hans").code == "zh-CN" && t::language_format("no").code == "nb");
    JAGE_CHECK(t::language_format("pt-PT").code == "pt" && t::language_format("xx").code.empty() && t::language_format("").code.empty());
    JAGE_CHECK(t::language_format("es-MX").code == "es-419" && t::language_format("es_US").code == "es-419" && t::language_format("es-AR").code == "es" && t::language_format("es-ES").code == "es");
    JAGE_CHECK(same(num("es-MX", 1234.5, "N1"), "1,234.5") && same(num("es-AR", 1234.5, "N1"), "1.234,5") && same(num("sw", 1234.5, "N1"), "1,234.5"));
    std::size_t rows = 0;
    for (const char* code : {"ar", "bg", "zh-CN", "zh-TW", "cs", "da", "nl", "en", "fi", "fr", "de", "el", "hu", "id", "it", "ja", "ko", "ms", "nb", "pl", "pt", "pt-BR", "ro", "ru", "es", "es-419", "sv", "th", "tr", "uk", "vi"})
        if (t::language_format(code).code == code) ++rows;
    JAGE_CHECK(rows == 31 && t::language_formats().size() == 31);
}

JAGE_TEST(format, the_game_date_terms) {
    JAGE_CHECK(same(date("en", kGameDay, "d MMM yyyy  HH:mm"), "1 Mar 1650  08:54") && same(date("de", kGameDay, "d.M.yyyy  HH:mm"), "1.3.1650  08:54"));
    JAGE_CHECK(same(date("en", kGameDay, "d MMM yyyy HH:mm"), "1 Mar 1650 08:54") && same(date("de", kGameDay, "d.M.yyyy HH:mm"), "1.3.1650 08:54"));
    JAGE_CHECK(same(date("en", kGameDay, "MMMM d, yyyy   HH:mm"), "March 1, 1650   08:54") && same(date("de", kGameDay, "d. MMMM yyyy   HH:mm"), "1. März 1650   08:54"));
}

JAGE_TEST(format, standard_date_forms) {
    JAGE_CHECK(same(date("en", kClanDay, "d"), "3/1/2026") && same(date("en", kClanDay, "t"), "8:54 AM") && same(date("en", kClanDay, "g"), "3/1/2026 8:54 AM"));
    JAGE_CHECK(same(date("de", kClanDay, "d"), "01.03.2026") && same(date("de", kClanDay, "g"), "01.03.2026 08:54") && same(date("", kGameDay, "g"), "03/01/1650 08:54"));
    JAGE_CHECK(same(date("zh-TW", kClanDay, "g"), "2026/3/1 上午8:54") && same(date("hu", kClanDay, "d"), "2026. 03. 01."));
    for (const std::string_view f : {"D", "T", "G", "O", "x", ""}) JAGE_CHECK(same(date("en", kClanDay, f), "<refused>"));
}

JAGE_TEST(format, month_names_genitive_and_stand_alone) {
    JAGE_CHECK(same(date("de", kGameDay, "d MMM"), "1 März") && same(date("de", kGameDay, "MMM yyyy"), "Mär 1650"));
    JAGE_CHECK(same(date("ru", kGameDay, "dd MMMM"), "01 марта") && same(date("ru", kGameDay, "MMMM"), "март"));
    JAGE_CHECK(same(date("pl", kGameDay, "MMMM d, yyyy"), "marca 1, 1650") && same(date("ru", kGameDay, "ddd MMM"), "вт март"));
}

JAGE_TEST(format, twelve_hour_clock) {
    JAGE_CHECK(same(date("", {2026, 11, 22, 0, 30, 0}, "h:mm tt"), "12:30 AM") && same(date("", {2026, 11, 22, 12, 5, 0}, "h:mm tt"), "12:05 PM"));
    JAGE_CHECK(same(date("en", kGameDay, "h:mm t"), "8:54 A") && same(date("en", kGameDay, "hh:mm:ss tt"), "08:54:07 AM"));
}

JAGE_TEST(format, weekday_names) {
    JAGE_CHECK(same(date("en", {2026, 11, 22}, "dddd"), "Sunday") && same(date("de", {2026, 11, 22}, "dddd"), "Sonntag") && same(date("en", kGameDay, "ddd"), "Tue"));
    JAGE_CHECK(same(date("en", {2000, 2, 29}, "dddd"), "Tuesday") && same(date("en", {1, 1, 1}, "dddd"), "Monday"));
}

JAGE_TEST(format, date_literals_and_separators) {
    JAGE_CHECK(same(date("es", kGameDay, "d 'de' MMMM"), "1 de marzo") && same(date("en", kGameDay, "'d' d \\d"), "d 1 d") && same(date("en", kGameDay, "%d"), "1"));
    JAGE_CHECK(same(date("en", kGameDay, "y yy yyy yyyyy"), "50 50 1650 01650") && same(date("de", kGameDay, "H/m/s"), "8.54.7") && same(date("da", kGameDay, "HH:mm"), "08.54"));
    JAGE_CHECK(same(date("th", kGameDay, "yyyy"), "2193") && same(date("th", kClanDay, "d"), "1/3/2569"));
}

JAGE_TEST(format, no_such_date) {
    JAGE_CHECK(date("en", {2025, 2, 29}, "d") == "<refused>" && date("en", {2026, 13, 1}, "d") == "<refused>" && date("en", {0, 1, 1}, "d") == "<refused>");
    JAGE_CHECK(date("en", {2024, 2, 29}, "d") == "2/29/2024" && date("en", {2026, 4, 31}, "d") == "<refused>" && date("en", {2026, 1, 1, 24}, "t") == "<refused>");
    char out[16];
    JAGE_CHECK(t::format_date(t::invariant_format(), {2025, 2, 29}, "d", std::span<char>(out)).error == t::FormatError::BadDate);
}

JAGE_TEST(format, refused_date_letters) {
    for (const std::string_view f : {"HH:mm:ss.fff", "HH:mm F", "yyyy z", "HH:mm K", "g yyyy", "'open", "HH\\"}) JAGE_CHECK(same(date("en", kGameDay, f), "<refused>"));
}

JAGE_TEST(format, no_process_locale) {
    const char* set = std::setlocale(LC_ALL, "de_DE.UTF-8");
    const std::string general = num("en", 1.5, ""), fixed = num("en", 1.5, "F2"), custom = num("en", 1.5, "0.0");
    std::setlocale(LC_ALL, "C");
    if (set == nullptr) std::printf("    de_DE.UTF-8 is not installed: the process locale stays C\n");
    JAGE_CHECK(general == "1.5" && fixed == "1.50" && custom == "1.5");
}

JAGE_TEST(format, pinned_table_of_every_language) {
    // three numbers and two dates per row: the output every platform and compiler must print
    std::string all;
    for (const t::LanguageFormat& row : t::language_formats()) {
        char buf[256];
        all += std::string(row.code) + "|";
        auto add = [&](t::FormatResult r) { all.append(buf, r.length); all += "|"; };
        add(t::format_number(row, -1234567.891, "N2", std::span<char>(buf)));
        add(t::format_number(row, 0.25f, "0.0", std::span<char>(buf)));
        add(t::format_number(row, std::int64_t{-42}, "", std::span<char>(buf)));
        add(t::format_date(row, kClanDay, "g", std::span<char>(buf)));
        add(t::format_date(row, kGameDay, "dddd d MMMM", std::span<char>(buf)));
        all += "\n";
    }
    const std::uint64_t digest = [&] {
        std::uint64_t h = 1469598103934665603ULL;
        for (const char c : all) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ULL; }
        return h;
    }();
    if (digest != kPinnedTableDigest) std::printf("%s    table digest %016llx\n", all.c_str(), static_cast<unsigned long long>(digest));
    JAGE_CHECK(digest == kPinnedTableDigest);
}

JAGE_TEST(format, format_bench) {
    const t::LanguageFormat& de = t::language_format("de");
    char buf[64];
    std::size_t sink = 0;
    auto time = [&](auto&& call) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) sink += call(i).length;
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 10000;
    };
    const double integer = time([&](int i) { return t::format_number(de, std::int64_t{1234567} + i, "N0", std::span<char>(buf)); });
    const double decimal = time([&](int i) { return t::format_number(de, 1234.5678 + i, "0.00", std::span<char>(buf)); });
    const double single = time([&](int i) { return t::format_number(de, 12.5f + static_cast<float>(i), "0.0", std::span<char>(buf)); });
    const double day = time([&](int i) { return t::format_date(de, {2026, 3, static_cast<std::uint8_t>(1 + i % 28), 8, 54, 0}, "d MMM yyyy  HH:mm", std::span<char>(buf)); });
    std::printf("    per call: int64 N0 %.3f us, double 0.00 %.3f us, float 0.0 %.3f us, date %.3f us (%zu bytes)\n", integer, decimal, single, day, sink);
    (void)jage::test::hang_guard("int64 N0", integer, 5, "us");
    (void)jage::test::hang_guard("double 0.00", decimal, 5, "us");
    (void)jage::test::hang_guard("float 0.0", single, 5, "us");
    (void)jage::test::hang_guard("date", day, 5, "us");
}
