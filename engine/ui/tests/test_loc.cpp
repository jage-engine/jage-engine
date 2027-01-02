#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <latch>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/loc_tools.hpp"
#include "jage/ui/localized_assets.hpp"
#include "jage/ui/text_layout.hpp"

namespace ui = jage::ui;
namespace t = jage::text;
namespace p = jage::platform;

namespace {
std::shared_ptr<t::LocalizationSource> sample() {
    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->add_language("de", "Deutsch");
    t::TermDefinition& title = src->define("menu/title");
    title.description = "main menu";
    title.max_length = 12;
    (void)src->define("menu/quit");
    (void)src->define("hud/apples");
    src->table("en")->entry("menu/title").value = "Main, \"Menu\"";
    src->table("de")->entry("menu/title").value = "Hauptmenü";
    src->table("en")->entry("menu/quit").value = "Quit {GAME}";
    src->table("de")->entry("menu/quit").value = "Beenden";
    t::TermEntry& a = src->table("en")->entry("hud/apples");
    a.value = "{count} apples";
    a.plurals = {{"one", "one apple"}, {"other", "{count} apples"}};
    a.specializations = {{"Touch", "tap apples", {}, {}}};
    return src;
}
}  // namespace

JAGE_TEST(loc_tools, concurrent_first_exports_write_identical_workbooks) {
    const auto left = sample(), right = sample();
    std::vector<std::uint8_t> a;
    std::latch start(2);
    jage::test::Thread worker([&] {
        start.arrive_and_wait();
        a = ui::export_xlsx(*left);
    });
    if (!worker.started()) return;
    start.arrive_and_wait();
    const auto b = ui::export_xlsx(*right);
    worker.join();
    JAGE_CHECK(!a.empty() && a == b);
}

namespace {
// A zip of one deflated entry "a" whose central directory states `usize`
std::vector<std::uint8_t> zip_of(const std::vector<std::uint8_t>& deflated, std::uint32_t usize) {
    std::vector<std::uint8_t> z;
    auto put = [&](std::uint32_t v, int n) { for (int i = 0; i < n; ++i) z.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    const auto csize = static_cast<std::uint32_t>(deflated.size());
    put(0x04034b50, 4); put(20, 2); put(0, 2); put(8, 2); put(0, 4); put(0, 4); put(csize, 4); put(usize, 4); put(1, 2); put(0, 2);
    z.push_back('a');
    z.insert(z.end(), deflated.begin(), deflated.end());
    const auto central = static_cast<std::uint32_t>(z.size());
    put(0x02014b50, 4); put(20, 2); put(20, 2); put(0, 2); put(8, 2); put(0, 4); put(0, 4); put(csize, 4); put(usize, 4); put(1, 2); put(0, 2); put(0, 2); put(0, 2); put(0, 2); put(0, 4); put(0, 4);
    z.push_back('a');
    const auto central_size = static_cast<std::uint32_t>(z.size()) - central;
    put(0x06054b50, 4); put(0, 2); put(0, 2); put(1, 2); put(1, 2); put(central_size, 4); put(central, 4); put(0, 2);
    return z;
}
std::string xlsx_refusal(const std::vector<std::uint8_t>& bytes) {
    t::LocalizationSource source;
    ui::ImportDiff diff;
    std::string error;
    return ui::import_xlsx(source, bytes, diff, error) ? std::string("imported") : error;
}
}  // namespace

JAGE_TEST(loc_tools, xlsx_entries_inflate_to_their_stated_size_and_no_further) {
    const std::vector<std::uint8_t> zlib = jage::assets::zlib_deflate(std::vector<std::uint8_t>(4096, 'x'));
    const std::vector<std::uint8_t> deflated(zlib.begin() + 2, zlib.end() - 4);
    const std::string over = xlsx_refusal(zip_of(deflated, 10)), under = xlsx_refusal(zip_of(deflated, 5000));
    JAGE_CHECK(over == "zip: a: deflate: output over its limit");
    JAGE_CHECK(under == "zip: a: inflates to 4096 bytes, its header says 5000");
    if (over != "zip: a: deflate: output over its limit") return;
    // a dynamic block whose one-bit code '0' is literal 0, and nothing after its tables
    JAGE_CHECK(xlsx_refusal(zip_of({0x05, 0xC0, 0x81, 0x08, 0x00, 0x00, 0x00, 0x00, 0xA0, 0xFD, 0xA9, 0x0F}, 1u << 30)) == "zip: a: deflate: truncated");
}

namespace {
std::vector<std::uint8_t> stored_zip(std::initializer_list<std::pair<std::string_view, std::string_view>> entries) {
    std::vector<std::uint8_t> out, central;
    auto put = [](std::vector<std::uint8_t>& d, std::uint32_t v, int n) { for (int i = 0; i < n; ++i) d.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    for (const auto& [name, body] : entries) {
        const auto off = static_cast<std::uint32_t>(out.size());
        const auto sz = static_cast<std::uint32_t>(body.size());
        const auto nl = static_cast<std::uint32_t>(name.size());
        put(out, 0x04034b50, 4); put(out, 20, 2); put(out, 0, 2); put(out, 0, 2); put(out, 0, 4); put(out, 0, 4); put(out, sz, 4); put(out, sz, 4); put(out, nl, 2); put(out, 0, 2);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), body.begin(), body.end());
        put(central, 0x02014b50, 4); put(central, 20, 2); put(central, 20, 2); put(central, 0, 2); put(central, 0, 2); put(central, 0, 4); put(central, 0, 4); put(central, sz, 4); put(central, sz, 4); put(central, nl, 2); put(central, 0, 2); put(central, 0, 2); put(central, 0, 2); put(central, 0, 2); put(central, 0, 4); put(central, off, 4);
        central.insert(central.end(), name.begin(), name.end());
    }
    const auto coff = static_cast<std::uint32_t>(out.size());
    out.insert(out.end(), central.begin(), central.end());
    const auto count = static_cast<std::uint32_t>(entries.size());
    put(out, 0x06054b50, 4); put(out, 0, 2); put(out, 0, 2); put(out, count, 2); put(out, count, 2); put(out, static_cast<std::uint32_t>(central.size()), 4); put(out, coff, 4); put(out, 0, 2);
    return out;
}
}  // namespace

JAGE_TEST(loc_tools, xlsx_refuses_oversized_columns_and_handles_sparse_and_malformed_sheets) {
    const auto sheet_zip = [](std::string_view sheet_xml, std::string_view shared_xml = {}) {
        if (shared_xml.empty()) return stored_zip({{"xl/worksheets/sheet1.xml", sheet_xml}});
        return stored_zip({{"xl/sharedStrings.xml", shared_xml}, {"xl/worksheets/sheet1.xml", sheet_xml}});
    };
    const std::string over_dutf = xlsx_refusal(sheet_zip(
        "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Key</t></is></c>"
        "<c r=\"B1\" t=\"inlineStr\"><is><t>Type</t></is></c><c r=\"C1\" t=\"inlineStr\"><is><t>Desc</t></is></c>"
        "<c r=\"DUTF-5\" t=\"inlineStr\"><is><t>en</t></is></c></row></sheetData></worksheet>"));
    const std::string over_xfe = xlsx_refusal(sheet_zip(
        "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Key</t></is></c>"
        "<c r=\"B1\" t=\"inlineStr\"><is><t>Type</t></is></c><c r=\"C1\" t=\"inlineStr\"><is><t>Desc</t></is></c>"
        "<c r=\"XFE1\" t=\"inlineStr\"><is><t>en</t></is></c></row></sheetData></worksheet>"));
    JAGE_CHECK(over_dutf == "xlsx: column reference out of range");
    JAGE_CHECK(over_xfe == "xlsx: column reference out of range");
    if (over_dutf != "xlsx: column reference out of range") return;
    JAGE_CHECK(xlsx_refusal(sheet_zip(
        "<worksheet><sheetData><row r=\"1\"><c r=\"AAAAAAAA1\" t=\"inlineStr\"><is><t>Key</t></is></c></row></sheetData></worksheet>")) == "xlsx: column reference out of range");

    // Sparse legal max column XFD (16384): only active header columns are projected into rows.
    {
        auto src = sample();
        ui::ImportDiff diff;
        std::string error;
        const std::vector<std::uint8_t> sparse = sheet_zip(
            "<worksheet><sheetData>"
            "<row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Key</t></is></c><c r=\"B1\" t=\"inlineStr\"><is><t>Type</t></is></c>"
            "<c r=\"C1\" t=\"inlineStr\"><is><t>Desc</t></is></c><c r=\"XFD1\" t=\"inlineStr\"><is><t>en</t></is></c></row>"
            "<row r=\"2\"><c r=\"A2\" t=\"inlineStr\"><is><t>menu/title</t></is></c><c r=\"XFD2\" t=\"inlineStr\"><is><t>Updated</t></is></c></row>"
            "</sheetData></worksheet>");
        JAGE_CHECK(ui::import_xlsx(*src, sparse, diff, error, true));
        JAGE_CHECK(diff.cells == 1 && src->table("en")->find("menu/title")->value == "Updated");
    }

    // Malformed XML tags, self-closing <t/> in shared strings and malformed numeric entities never crash or read past bounds.
    {
        auto src = sample();
        ui::ImportDiff diff;
        std::string error;
        const std::vector<std::uint8_t> weird = sheet_zip(
            "<worksheet><sheetData><row r=\"1\"/>"
            "<row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Key</t></is></c><c r=\"B1\" t=\"inlineStr\"><is><t>Type</t></is></c>"
            "<c r=\"C1\" t=\"inlineStr\"><is><t>Desc</t></is></c><c r=\"D1\" t=\"s\"><v>0</v></c></row>"
            "<row r=\"2\"><c r=\"A2\" t=\"inlineStr\"><is><t>menu/title</t></is></c>"
            "<c r=\"D2\" t=\"inlineStr\"><is><t>&#;ok&#x;&#99999999;</t></is></c><c r=\"E2\" t=\"inlineStr\"><is><t>unclosed</row>"
            "<row r=\"3\"><c r=\"A3\" t=\"inlineStr\"><is><t>dangling",
            "<sst><si><t/><t>en</t></si><si><t>unclosed</sst>");
        JAGE_CHECK(ui::import_xlsx(*src, weird, diff, error, true));
        JAGE_CHECK(src->table("en")->find("menu/title")->value == "&#;ok&#x;&#99999999;");
    }

    // Empty trailing language columns in CSV are skipped and direct cell_of matches plurals and specialisations.
    {
        auto src = sample();
        std::string csv = "Key,Type,Desc,en";
        csv.append(10000, ',');
        csv += "\nmenu/title,Text,main menu,NewTitle\nhud/apples#one,,,OneApple\nhud/apples@Touch,,,TapNow\n";
        ui::ImportDiff diff;
        std::string error;
        JAGE_CHECK(ui::import_table(*src, csv, ',', diff, error, true));
        JAGE_CHECK(diff.cells == 3 && src->table("en")->find("menu/title")->value == "NewTitle");
        JAGE_CHECK(src->table("en")->find("hud/apples")->plurals[0].text == "OneApple");
        JAGE_CHECK(src->table("en")->find("hud/apples")->specialization("Touch")->value == "TapNow");
    }
}

JAGE_TEST(loc_tools, an_input_asset_asks_for_the_terms_of_its_map_actions_and_scopes) {
    auto src = sample();
    const jage::test::TempDir folder("locinput", false);
    const std::string& dir = folder.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "input")));
    JAGE_CHECK(p::write_text(p::join(dir, "input/controls.actions.json"),
        R"({"format": "jage-input-actions", "version": 2, "name": "menu/title", "actions": [
            {"name": "Use", "kind": "Button", "scopes": ["foot"], "bindings": [{"path": "<Keyboard>/e"}]},
            {"name": "Move", "kind": "Axis", "bindings": [{"negative": "<Keyboard>/a", "positive": "<Keyboard>/d"}]}]})"));
    const std::vector<std::string> paths = {dir};
    const ui::UsageReport r = ui::scan_usages(*src, paths);
    const std::vector<std::string> wanted = {"input.menu/title", "input.menu/title.Use", "input.menu/title.scope.foot", "input.menu/title.Move"};
    JAGE_CHECK(r.missing == wanted);
    JAGE_CHECK(r.usages.size() == 6 && r.usages[5].term == "input.menu/title.Move.positive" && r.usages[5].kind == "input-side");
}

JAGE_TEST(loc_tools, scan_rename_csv_xlsx_round_trips_and_validation) {
    auto src = sample();
    const jage::test::TempDir dir_tmp_1("loctools", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "ui")) && p::create_directories(p::join(dir, "src")));
    JAGE_CHECK(p::write_text(p::join(dir, "ui/menu.uxml"), "<UI><Label loc=\"menu/title\"/><Button loc=\"menu/quit\"/><Label loc=\"menu/missing\"/></UI>\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "src/game.cpp"), "auto s = loc.localize(\"menu/quit\");\nJAGE_TERM(\"hud/apples\");\n"));
    const std::vector<std::string> paths = {dir};
    ui::UsageReport r = ui::scan_usages(*src, paths);
    JAGE_CHECK(r.usages.size() == 5 && r.missing.size() == 1 && r.missing[0] == "menu/missing" && r.unused.empty());
    // rename rewrites markup and source references and moves the entries
    std::string error;
    const std::vector<std::string> changed = ui::rename_term(*src, "menu/quit", "menu/exit", paths, error);
    JAGE_CHECK(error.empty() && changed.size() == 2 && src->term("menu/exit") != nullptr && src->table("de")->find("menu/exit")->value == "Beenden");
    std::string markup;
    JAGE_CHECK(p::read_text(p::join(dir, "ui/menu.uxml"), markup) && markup.find("loc=\"menu/exit\"") != std::string::npos && markup.find("menu/quit") == std::string::npos);
    r = ui::scan_usages(*src, paths);
    JAGE_CHECK(r.usages.size() == 5 && r.missing.size() == 1);
    // CSV export and import round trip (quotes, umlauts, plural rows, specialisations)
    const std::string csv = ui::export_table(*src, ',');
    JAGE_CHECK(csv.starts_with("Key,Type,Desc,en,de\n") && csv.find("\"Main, \"\"Menu\"\"\"") != std::string::npos && csv.find("hud/apples#one,,,one apple,") != std::string::npos && csv.find("hud/apples@Touch,,,tap apples,") != std::string::npos);
    t::LocalizationSource back;
    ui::ImportDiff diff;
    JAGE_CHECK(ui::import_table(back, csv, ',', diff, error) && diff.added.size() == 3 && back.table("en")->find("hud/apples")->plurals.size() == 2 && back.table("en")->find("hud/apples")->specialization("Touch") != nullptr && back.table("de")->find("menu/title")->value == "Hauptmenü");
    JAGE_CHECK(back.term("menu/title")->description == "main menu");
    JAGE_CHECK(ui::export_table(back, ',') == csv);
    // the diff of a changed cell against the existing source, dry run leaves the source alone
    std::string edited = csv;
    edited.replace(edited.find("Beenden"), 7, "Verlassen");
    ui::ImportDiff d2;
    JAGE_CHECK(ui::import_table(*src, edited, ',', d2, error, false) && d2.changed.size() == 1 && d2.changed[0] == "menu/exit [de]" && d2.cells == 1 && src->table("de")->find("menu/exit")->value == "Beenden");
    JAGE_CHECK(ui::import_table(*src, edited, ',', d2, error, true) && src->table("de")->find("menu/exit")->value == "Verlassen");
    // TSV
    const std::string tsv = ui::export_table(*src, '\t');
    t::LocalizationSource from_tsv;
    JAGE_CHECK(ui::import_table(from_tsv, tsv, '\t', diff, error) && ui::export_table(from_tsv, '\t') == tsv);
    // XLSX: one worksheet per category, stored zip, inline strings; reads back to the same table
    const std::vector<std::uint8_t> xlsx = ui::export_xlsx(*src);
    JAGE_CHECK(xlsx.size() > 1000 && xlsx[0] == 'P' && xlsx[1] == 'K');
    t::LocalizationSource from_xlsx;
    JAGE_CHECK(ui::import_xlsx(from_xlsx, xlsx, diff, error) && ui::export_table(from_xlsx, ',') == ui::export_table(*src, ','));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    // validation: missing translation, placeholder mismatch, max length
    src->table("de")->entry("menu/exit").value = "Verlassen {SPIEL}";
    src->table("de")->entry("menu/title").value = "Ein sehr langes Hauptmenü";
    const std::vector<ui::ValidationIssue> issues = ui::validate_source(*src);
    bool missing = false, placeholder = false, length = false;
    for (const ui::ValidationIssue& i : issues) { if (i.term == "hud/apples" && i.language == "de" && i.message == "missing translation") missing = true; if (i.term == "menu/exit" && i.severity == 2) placeholder = true; if (i.term == "menu/title" && i.message.find("longer") != std::string::npos) length = true; }
    JAGE_CHECK(missing && placeholder && length);
    (void)p::remove_directory(dir);
}

// The coverage of a source's voices: files bound by their names, every kind of gap, and who a line names.
JAGE_TEST(loc_tools, voices_bind_by_file_name_and_the_report_names_every_gap) {
    const jage::test::TempDir dir("loc-voices");
    const auto src = sample();
    t::TermDefinition& quit = src->define("menu/quit");
    quit.voiced = true;
    quit.speaker = "names/bridge";
    (void)src->define("names/bridge");
    src->table("en")->entry("names/bridge").value = "Bridge";
    const auto file = [&](const char* path) {
        const std::string full = p::join(dir.path(), "assets/" + std::string(path));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(full))) && p::write_text(full, "x"));
    };
    file("voice/en/menu/title.wav");
    file("voice/en/menu/quit.ogg");
    file("voice/de/menu/title.flac");
    file("voice/de/other.wav");
    file("voice/de/notes.txt");
    ui::VoiceScan scan;
    std::string error;
    JAGE_CHECK(!ui::scan_voices(*src, dir.path(), "voice/{term}", false, scan, error) && error.find("{language}") != std::string::npos);
    JAGE_CHECK(!ui::scan_voices(*src, dir.path(), "../{language}/{term}", false, scan, error));
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, false, scan, error) && scan.bound.size() == 3 && scan.kept == 0);
    const auto count = [](const ui::VoiceReport& r, const char* kind) { return std::ranges::count(r.issues, std::string(kind), &ui::VoiceIssue::kind); };
    const auto report = [&](std::string_view language = {}) { ui::VoiceReport made; JAGE_CHECK(ui::voice_report(*src, dir.path(), made, error, language)); return made; };
    ui::VoiceReport r = report();
    JAGE_CHECK(r.languages.size() == 2 && r.languages[0].lines == 2 && r.languages[0].bound == 2 && r.languages[1].bound == 1 && r.languages[1].no_clip == 1);
    // the line {GAME} fills cannot be spoken as it is read; one sound file answers to no line
    JAGE_CHECK(count(r, "no_clip") == 1 && count(r, "parameters") == 1 && count(r, "outdated") == 0 && count(r, "no_line") == 1);
    // a changed text, a clip whose file is gone, a clip whose text is gone
    src->table("de")->entry("menu/title").value = "Hauptseite";
    src->table("en")->entry("menu/quit").value.clear();
    JAGE_CHECK(ui::bind_voice(*src, dir.path(), "menu/title", "en", "voice/en/gone.wav", error));
    r = report();
    JAGE_CHECK(count(r, "outdated") == 1 && count(r, "no_file") == 1 && count(r, "no_text") == 1);
    // a scan keeps a recording of the old text, and takes it for the new one when told
    ui::VoiceScan again;
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, false, again, error) && again.kept == 2 && count(report(), "outdated") == 1);
    ui::VoiceScan taken;
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, true, taken, error) && taken.kept == 0 && count(report(), "outdated") == 0);
    // one language alone lists what it lacks although nothing of it was recorded
    (void)src->add_language("fr");
    JAGE_CHECK(count(report(), "no_clip") == 1 && count(report("fr"), "no_clip") == 2);
    JAGE_CHECK(!ui::bind_voice(*src, dir.path(), "nobody", "en", "a.wav", error) && !ui::bind_voice(*src, dir.path(), "menu/title", "it", "a.wav", error));
    JAGE_CHECK(ui::bind_voice(*src, dir.path(), "menu/title", "en", "", error) && src->table("en")->find("menu/title")->voice.clip.empty());
    // a name used by a speaker is used, and code that says a line uses its term
    JAGE_CHECK(p::write_text(p::join(dir.path(), "Talk.cs"), "VoiceOver.Say(\"menu/title\");"));
    const std::vector<std::string> paths{p::join(dir.path(), "Talk.cs")};
    const ui::UsageReport used = ui::scan_usages(*src, paths);
    JAGE_CHECK(std::ranges::find(used.unused, "names/bridge") == used.unused.end() && std::ranges::find(used.unused, "menu/title") == used.unused.end() && used.missing.empty());
}

// Bug: a report's pattern with ".." listed the sound files beside the project, and a clip bound there was looked up.
JAGE_TEST(loc_tools, a_voice_pattern_or_clip_never_leaves_the_project) {
    const jage::test::TempDir dir("loc-voices-reach");
    const std::string project = p::join(dir.path(), "project"), beside = p::join(dir.path(), "beside");
    const auto src = sample();
    for (const std::string& file : {p::join(project, "assets/voice/en/menu/title.wav"), p::join(beside, "en/menu/title.wav"), p::join(beside, "secret.wav")})
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(file))) && p::write_text(file, "x"));
    std::string error;
    const auto refused = [&](const std::string& pattern) {
        ui::VoiceReport r;
        ui::VoiceScan scan;
        const bool told = ui::voice_report(*src, project, r, error, {}, pattern);
        if (told) for (const ui::VoiceIssue& i : r.issues) std::printf("    %s lists %s %s\n", pattern.c_str(), i.kind.c_str(), i.clip.c_str());
        return !told && r.issues.empty() && !error.empty() && !ui::scan_voices(*src, project, pattern, false, scan, error) && scan.bound.empty();
    };
    JAGE_CHECK(refused("../../beside/{language}/{term}") && refused("voice/../../../beside/{language}/{term}") && refused(p::join(beside, "{language}/{term}")) && refused(""));
    if (p::create_symlink(beside, p::join(project, "assets/linked"))) JAGE_CHECK(refused("linked/{language}/{term}"));
    else std::printf("    this account may make no links\n");
    for (const std::string& clip : {std::string("../../beside/secret.wav"), p::join(beside, "secret.wav")}) JAGE_CHECK(!ui::bind_voice(*src, project, "menu/title", "en", clip, error) && src->table("en")->find("menu/title")->voice.clip.empty());
    // a table written by hand names one: it counts as a line without its file, whether the file exists or not
    ui::VoiceReport r;
    src->table("en")->entry("menu/title").voice.clip = "../../beside/secret.wav";
    JAGE_CHECK(ui::voice_report(*src, project, r, error) && r.languages[0].no_file == 1);
}

// Bug: a scan replaced a clip somebody had chosen, and one bound by its asset id, with today's text as recorded.
JAGE_TEST(loc_tools, a_scan_keeps_a_chosen_clip_and_one_bound_by_its_id) {
    const jage::test::TempDir dir("loc-voices-chosen");
    const auto src = sample();
    for (const char* f : {"voice/en/menu/title.wav", "voice/en/menu/quit.wav", "studio/take7.wav"}) {
        const std::string full = p::join(dir.path(), "assets/" + std::string(f));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(full))) && p::write_text(full, "x"));
    }
    const std::string id = "00000000000000a1";
    JAGE_CHECK(p::write_text(p::join(dir.path(), "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "voice/en/menu/quit.wav", "licence": "proprietary"}]})"));
    std::string error;
    JAGE_CHECK(ui::bind_voice(*src, dir.path(), "menu/title", "en", "studio/take7.wav", error) && ui::bind_voice(*src, dir.path(), "menu/quit", "en", id, error));
    const auto voice = [&](const char* term) { return src->table("en")->find(term)->voice; };
    const std::string recorded = voice("menu/quit").text;
    src->table("en")->entry("menu/quit").value = "Leave";
    ui::VoiceScan scan, accepted;
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, false, scan, error) && scan.bound.empty() && scan.kept == 2);
    JAGE_CHECK(voice("menu/title").clip == "studio/take7.wav" && voice("menu/quit").clip == id && voice("menu/quit").text == recorded);
    // accepted: the file the pattern names takes today's text and stays bound by its id, the chosen clip stays as it is
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, true, accepted, error) && accepted.kept == 1 && accepted.bound.size() == 1 && voice("menu/quit").clip == id && voice("menu/quit").text == t::voice_text_hash("Leave"));
    // a chosen clip that is gone makes room for the file the pattern names
    JAGE_CHECK(p::remove_file(p::join(dir.path(), "assets/studio/take7.wav")));
    ui::VoiceScan found;
    JAGE_CHECK(ui::scan_voices(*src, dir.path(), ui::kVoicePattern, false, found, error) && voice("menu/title").clip == "voice/en/menu/title.wav");
}

JAGE_TEST(loc_binding, a_placeholders_translation_leaves_the_value_alone) {
    auto manager = std::make_shared<t::LocalizationManager>();
    manager->add_source(sample());
    JAGE_CHECK(manager->set_language("en"));
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="f" placeholder="Title" loc="menu/title"/><TextField name="pw" password="true" placeholder="Title" loc="menu/title"/></UI>)"));
    doc.set_localization(manager);
    doc.set_size(320, 100);
    JAGE_CHECK(doc.update());
    ui::Element& field = *doc.find("f");
    JAGE_CHECK(field.text().empty() && field.attribute("placeholder") == "Main, \"Menu\"");
    field.set_text("Jo");
    JAGE_CHECK(manager->set_language("de") && doc.update());
    JAGE_CHECK(field.text() == "Jo" && field.attribute("placeholder") == "Hauptmenü");
    JAGE_CHECK(doc.find("pw")->text().empty() && doc.find("pw")->attribute("placeholder") == "Hauptmenü");
}

JAGE_TEST(loc_binding, documents_take_terms_from_the_manager_and_follow_language_changes) {
    auto src = sample();
    auto manager = std::make_shared<t::LocalizationManager>();
    manager->add_source(src);
    JAGE_CHECK(manager->set_language("en"));
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="title" loc="menu/title"/><Button name="quit" loc="menu/quit"/><Dropdown name="dd" loc-choices="menu/title,menu/quit"/></UI>)"));
    doc.set_localization(manager);
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("title")->style().language == "en");
    JAGE_CHECK(doc.find("title")->text() == "Main, \"Menu\"" && doc.find("quit")->text() == "Quit {GAME}" && doc.find("dd")->attribute("choices") == "Main\\, \"Menu\",Quit {GAME}");
    JAGE_CHECK(manager->set_language("de") && doc.update() && doc.find("title")->text() == "Hauptmenü" && doc.find("quit")->text() == "Beenden");
    JAGE_CHECK(doc.find("title")->style().language == "de");
}

namespace {
void collect_loc_diagnostic(const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }
}  // namespace

// A password field takes no localisation binding: its typed text survives a language change and an emptied key; its caption follows
JAGE_TEST(loc_binding, a_password_field_ignores_bind_loc_and_its_caption_follows_the_language) {
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink(&collect_loc_diagnostic, &messages);
    auto src = sample();
    auto manager = std::make_shared<t::LocalizationManager>();
    manager->add_source(src);
    JAGE_CHECK(manager->set_language("en"));
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement><Label name="cap" bind-loc="login.caption"/><TextField name="pw" password="true" bind-loc="login.term" style="width: 120px"/></VisualElement></UI>)"));
    jage::core::json::Value root;
    jage::core::json::ParseError err;
    JAGE_CHECK(jage::core::json::parse(R"({"login": {"caption": "menu/title", "term": "menu/quit"}})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_localization(manager);
    doc.set_size(300, 200);
    (void)doc.update();
    ui::Element* pw = doc.find("pw");
    doc.focus(pw);
    doc.text_input("q29");
    (void)doc.update();
    JAGE_CHECK(manager->set_language("de"));
    (void)doc.update();
    const std::string after_language = pw->text();
    JAGE_CHECK(source->set("login.term", jage::core::json::Value(std::string())));
    (void)doc.update();
    jage::core::replace_diagnostic_sink(old, old_user);
    std::size_t naming = 0;
    for (std::size_t at = messages.find("'pw'"); at != std::string::npos; at = messages.find("'pw'", at + 1)) ++naming;
    std::printf("    after the language change \"%s\", after the emptied key \"%s\", loc \"%s\", caption \"%s\", diagnostics naming pw %zu\n", after_language.c_str(), pw->text().c_str(), pw->attribute("loc").c_str(), doc.find("cap")->text().c_str(), naming);
    JAGE_CHECK(after_language == "q29" && pw->text() == "q29" && pw->attribute("loc").empty() && doc.find("cap")->text() == "Hauptmen\xC3\xBC" && naming == 1);
}

JAGE_TEST(loc_tools, add_language_writes_the_native_name_of_a_new_and_a_listed_language) {
    const jage::core::Command* loc = jage::core::find_command("loc");
    JAGE_CHECK(loc != nullptr);
    if (loc == nullptr) return;
    const jage::test::TempDir dir("locnative", false);
    const std::string folder = p::join(dir.path(), "loc");
    const auto run = [&](std::initializer_list<std::string_view> args) { return loc->fn(std::span(args.begin(), args.size())); };
    JAGE_CHECK(run({"create", folder, "en"}) == 0);
    JAGE_CHECK(run({"add-language", folder, "de", "German", "--native", "Deutsch"}) == 0 && run({"add-language", folder, "en", "--native", "English"}) == 0);
    JAGE_CHECK(run({"add-language", folder, "fr", "--native"}) == 2 && run({"add-language", folder, "fr", "French", "Francais"}) == 2);
    t::LocalizationSource src;
    std::string error;
    JAGE_CHECK(src.load(folder, error));
    JAGE_CHECK(src.language("de") != nullptr && src.language("de")->name == "German" && src.language("de")->native_name == "Deutsch");
    JAGE_CHECK(src.language("en") != nullptr && src.language("en")->native_name == "English" && src.language("fr") == nullptr);
}

namespace {

std::vector<std::uint8_t> make_tiny_png(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    jage::assets::Image img;
    img.width = 4;
    img.height = 4;
    img.pixels.resize(4u * 4u * 4u);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i + 0] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = b;
        img.pixels[i + 3] = 255;
    }
    return jage::assets::encode_png(img);
}

std::vector<std::uint8_t> make_tiny_wav() {
    const std::uint32_t sample_rate = 8000, frames = 80;
    const std::uint32_t data_bytes = frames * 2;
    const std::uint32_t riff_size = 36 + data_bytes;
    std::vector<std::uint8_t> out(44 + data_bytes, 0);
    std::memcpy(out.data(), "RIFF", 4);
    std::memcpy(out.data() + 4, &riff_size, 4);
    std::memcpy(out.data() + 8, "WAVEfmt ", 8);
    const std::uint32_t fmt_size = 16;
    const std::uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    const std::uint32_t byte_rate = sample_rate * 2;
    std::memcpy(out.data() + 16, &fmt_size, 4);
    std::memcpy(out.data() + 20, &pcm, 2);
    std::memcpy(out.data() + 22, &ch, 2);
    std::memcpy(out.data() + 24, &sample_rate, 4);
    std::memcpy(out.data() + 28, &byte_rate, 4);
    std::memcpy(out.data() + 32, &align, 2);
    std::memcpy(out.data() + 34, &bits, 2);
    std::memcpy(out.data() + 36, "data", 4);
    std::memcpy(out.data() + 40, &data_bytes, 4);
    return out;
}

class TrackingProjectResolver final : public ui::ProjectLocalizedAssetResolver {
public:
    using ProjectLocalizedAssetResolver::ProjectLocalizedAssetResolver;
    int live_handles = 0;
    int acquired = 0;
    int released = 0;
    std::uint64_t next_synthetic = 1000;

    bool resolve(ui::LocalizedAssetKind kind, std::string_view raw, ui::ResolvedLocalizedAsset& out, std::string& reason) override {
        if (!ui::ProjectLocalizedAssetResolver::resolve(kind, raw, out, reason)) return false;
        if (out.handle == 0) out.handle = next_synthetic++;
        ++live_handles;
        ++acquired;
        return true;
    }

    void release(ui::LocalizedAssetKind kind, std::uint64_t handle) override {
        if (handle == 0) return;
        if (handle < 1000) ui::ProjectLocalizedAssetResolver::release(kind, handle);
        --live_handles;
        ++released;
    }
};

struct BuiltGameTree final : p::MountedTree {
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    mutable std::mutex read_mutex;
    mutable std::map<std::string, int, std::less<>> read_counts;
    std::string watch_rel;
    mutable std::atomic<std::uint64_t> watched_read_thread{0};
    mutable std::atomic<bool> watch_started{false};
    mutable std::atomic<bool> block_watch{false};

    void put_text(std::string key, std::string_view text) {
        files[std::move(key)] = std::vector<std::uint8_t>(text.begin(), text.end());
    }
    int reads_of(std::string_view rel) const {
        std::lock_guard lock(read_mutex);
        const auto it = read_counts.find(rel);
        return it == read_counts.end() ? 0 : it->second;
    }
    bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
        {
            std::lock_guard lock(read_mutex);
            ++read_counts[std::string(rel)];
        }
        if (!watch_rel.empty() && rel == watch_rel) {
            watched_read_thread.store(p::current_thread_id(), std::memory_order_release);
            watch_started.store(true, std::memory_order_release);
            while (block_watch.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        }
        const auto it = files.find(rel);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view rel, p::FileInfo& out) const override {
        out = {};
        out.name = std::string(p::file_name(rel));
        if (const auto it = files.find(rel); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = rel.empty() ? std::string() : std::string(rel) + "/";
        for (const auto& [k, _] : files) if (k.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view rel, std::vector<p::FileInfo>& out) const override {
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

JAGE_TEST(loc_binding, localized_asset_terms_resolve_all_four_kinds_and_handle_changes_fallbacks_and_empty_terms) {
    const jage::test::TempDir tmp("ui-loc-assets", false);
    const std::string root = tmp.path();
    const std::string font_dir = ui::engine_font_directory();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/fonts")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/audio")));
    JAGE_CHECK(p::create_directories(p::join(root, "movies")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Regular.ttf"), p::join(root, "assets/fonts/en.ttf")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Bold.ttf"), p::join(root, "assets/fonts/de.ttf")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/flag_en.png"), make_tiny_png(220, 40, 40)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/flag_de.png"), make_tiny_png(40, 180, 40)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/flag_alt.png"), make_tiny_png(40, 80, 220)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/audio/greet_en.wav"), make_tiny_wav()));
    JAGE_CHECK(p::write_file(p::join(root, "assets/audio/greet_de.wav"), make_tiny_wav()));
    JAGE_CHECK(p::write_text(p::join(root, "movies/intro_en.mp4"), "ftypisom"));
    JAGE_CHECK(p::write_text(p::join(root, "movies/intro_de.mp4"), "ftypisom"));
    JAGE_CHECK(p::write_text(p::join(root, "movies/not_video.txt"), "plain"));

    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto rec_flag_en = db.find_path("ui/flag_en.png");
    const auto rec_flag_de = db.find_path("ui/flag_de.png");
    const auto rec_flag_alt = db.find_path("ui/flag_alt.png");
    const auto rec_font_en = db.find_path("fonts/en.ttf");
    const auto rec_font_de = db.find_path("fonts/de.ttf");
    const auto rec_audio_en = db.find_path("audio/greet_en.wav");
    const auto rec_audio_de = db.find_path("audio/greet_de.wav");
    JAGE_CHECK(rec_flag_en && rec_flag_de && rec_flag_alt && rec_font_en && rec_font_de && rec_audio_en && rec_audio_de);

    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    auto& de = src->add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    auto& fr = src->add_language("fr", "Francais");
    fr.fallbacks = {"en"};
    (void)src->define("menu/title", t::TermType::Text);
    (void)src->define("asset/font", t::TermType::Font);
    (void)src->define("asset/sprite", t::TermType::Image);
    (void)src->define("asset/audio", t::TermType::Audio);
    (void)src->define("asset/video", t::TermType::Video);
    (void)src->define("asset/broken_sprite", t::TermType::Image);
    (void)src->define("asset/wrong_font", t::TermType::Font);
    (void)src->define("asset/dead_audio", t::TermType::Audio);
    (void)src->define("asset/wrong_video", t::TermType::Video);

    src->table("en")->entry("menu/title").value = "Title EN";
    src->table("de")->entry("menu/title").value = "Titel DE";
    src->table("en")->entry("asset/font").value = "fonts/en.ttf";
    src->table("de")->entry("asset/font").value = "fonts/de.ttf";
    src->table("en")->entry("asset/sprite").value = "ui/flag_en.png";
    src->table("de")->entry("asset/sprite").value = "ui/flag_de.png";
    src->table("en")->entry("asset/audio").value = "audio/greet_en.wav";
    src->table("de")->entry("asset/audio").value = "audio/greet_de.wav";
    src->table("en")->entry("asset/video").value = "movies/intro_en.mp4";
    src->table("de")->entry("asset/video").value = "movies/intro_de.mp4";
    // Fallback and diagnostic scenarios: absent sprite, wrong-type font (.wav), dead audio without fallback, wrong-type video (.txt).
    src->table("en")->entry("asset/broken_sprite").value = "ui/flag_en.png";
    src->table("de")->entry("asset/broken_sprite").value = "ui/does_not_exist.png";
    src->table("en")->entry("asset/wrong_font").value = "fonts/en.ttf";
    src->table("de")->entry("asset/wrong_font").value = "audio/greet_de.wav";
    src->table("en")->entry("asset/dead_audio").value = "audio/greet_en.wav";
    src->table("de")->entry("asset/dead_audio").value = "ui/flag_de.png";
    src->table("fr")->entry("asset/dead_audio").value = "audio/missing_fr.wav";
    src->table("en")->entry("asset/wrong_video").value = "movies/intro_en.mp4";
    src->table("de")->entry("asset/wrong_video").value = "movies/not_video.txt";

    auto mgr = std::make_shared<t::LocalizationManager>();
    mgr->add_source(src);
    JAGE_CHECK(mgr->set_language("en"));

    auto fonts = std::make_shared<ui::FontSet>();
    auto resolver = std::make_shared<TrackingProjectResolver>(&db, root, fonts);

    void* old_user = nullptr;
    const jage::core::DiagnosticSink old_sink = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink(&collect_loc_diagnostic, &messages);

    {
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI>
            <Label name="lbl" loc="menu/title" bind-loc-font="vm.font" bind-loc-audio="vm.audio" bind-loc-video="vm.video"/>
            <Image name="img" bind-loc-sprite="vm.sprite"/>
            <VisualElement name="bg" loc-sprite="asset/broken_sprite"/>
            <Label name="wf" loc-font="asset/wrong_font"/>
            <Label name="wv" loc-video="asset/wrong_video"/>
        </UI>)"));
        jage::core::json::Value data_root;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(R"({"vm":{"font":"asset/font","sprite":"asset/sprite","audio":"asset/audio","video":"asset/video"}})", data_root, perr));
        auto ds = std::make_shared<ui::JsonSource>(data_root);
        doc.set_data_source(ds);
        doc.set_localization(mgr);
        doc.set_localized_asset_resolver(resolver);
        doc.set_size(400, 300);
        JAGE_CHECK(doc.update());

        ui::Element* lbl = doc.find("lbl");
        ui::Element* img = doc.find("img");
        ui::Element* bg = doc.find("bg");
        ui::Element* wf = doc.find("wf");
        ui::Element* wv = doc.find("wv");
        JAGE_CHECK(lbl && img && bg && wf && wv);

        // Initial en state: all 7 asset bindings resolved cleanly, existing string binding intact, 0 warnings.
        JAGE_CHECK(lbl->text() == "Title EN");
        JAGE_CHECK(lbl->style().font_family == "loc-font-" + rec_font_en->id.str());
        JAGE_CHECK(img->attribute("src") == "jage-texture:" + rec_flag_en->id.str());
        JAGE_CHECK(lbl->attribute("data-loc-audio") == "audio/greet_en.wav");
        JAGE_CHECK(lbl->attribute("data-loc-video") == "movies/intro_en.mp4");
        JAGE_CHECK(bg->style().background_image == "jage-texture:" + rec_flag_en->id.str());
        JAGE_CHECK(resolver->live_handles == 7 && messages.empty());

        // Language switch en -> de: valid terms switch, absent/wrong-type terms emit diagnostics and fall back to en, old handles released.
        const int acquired_en = resolver->acquired;
        JAGE_CHECK(mgr->set_language("de") && doc.update());
        JAGE_CHECK(lbl->text() == "Titel DE");
        JAGE_CHECK(lbl->style().font_family == "loc-font-" + rec_font_de->id.str());
        JAGE_CHECK(img->attribute("src") == "jage-texture:" + rec_flag_de->id.str());
        JAGE_CHECK(lbl->attribute("data-loc-audio") == "audio/greet_de.wav");
        JAGE_CHECK(lbl->attribute("data-loc-video") == "movies/intro_de.mp4");
        // Fallback assets on de: broken_sprite, wrong_font, wrong_video all fell back to en with diagnostics.
        const ui::ResolvedLocalizedAsset* bg_res = doc.localized_asset(*bg, ui::LocalizedAssetKind::Sprite);
        const ui::ResolvedLocalizedAsset* wf_res = doc.localized_asset(*wf, ui::LocalizedAssetKind::Font);
        const ui::ResolvedLocalizedAsset* wv_res = doc.localized_asset(*wv, ui::LocalizedAssetKind::Video);
        JAGE_CHECK(bg_res && bg_res->fallback && bg_res->language == "en" && bg_res->asset_id == rec_flag_en->id.value);
        JAGE_CHECK(wf_res && wf_res->fallback && wf_res->language == "en" && wf_res->asset_id == rec_font_en->id.value);
        JAGE_CHECK(wv_res && wv_res->fallback && wv_res->language == "en" && wv_res->value == "movies/intro_en.mp4");
        JAGE_CHECK(messages.find("does_not_exist.png") != std::string::npos);
        JAGE_CHECK(messages.find("wrong asset type") != std::string::npos);
        JAGE_CHECK(messages.find("not_video.txt") != std::string::npos);
        JAGE_CHECK(resolver->live_handles == 7 && resolver->acquired > acquired_en && resolver->released == resolver->acquired - resolver->live_handles);

        // Source change: higher-priority source overrides de sprite and releases old handle.
        auto patch_src = std::make_shared<t::LocalizationSource>();
        patch_src->name = "patch";
        patch_src->base_language = "en";
        (void)patch_src->add_language("de", "Deutsch");
        (void)patch_src->define("asset/sprite", t::TermType::Image);
        patch_src->table("de")->entry("asset/sprite").value = "ui/flag_alt.png";
        mgr->add_source(patch_src, 10);
        JAGE_CHECK(doc.update());
        JAGE_CHECK(img->attribute("src") == "jage-texture:" + rec_flag_alt->id.str());
        JAGE_CHECK(resolver->live_handles == 7);

        // Wrong-type audio with no valid fallback clears stale value and releases old handle.
        auto strict_src = std::make_shared<t::LocalizationSource>();
        strict_src->base_language = "en";
        strict_src->missing_policy = t::MissingPolicy::Empty;
        (void)strict_src->add_language("en", "English");
        (void)strict_src->define("asset/audio", t::TermType::Audio);
        strict_src->table("en")->entry("asset/audio").value = "ui/flag_en.png";
        mgr->clear_sources();
        mgr->add_source(strict_src, 0);
        JAGE_CHECK(mgr->set_language("en") && doc.update());
        JAGE_CHECK(lbl->attribute("data-loc-audio").empty() && doc.localized_asset(*lbl, ui::LocalizedAssetKind::Audio) == nullptr);
        JAGE_CHECK(messages.find("expected audio") != std::string::npos);

        // Restore original source, then set all bound terms to empty: releases every held handle, zero stale values, zero new diagnostics.
        mgr->clear_sources();
        mgr->add_source(src, 0);
        JAGE_CHECK(mgr->set_language("en") && doc.update());
        JAGE_CHECK(resolver->live_handles == 7);
        const std::size_t msg_before_empty = messages.size();
        JAGE_CHECK(ds->set("vm.font", jage::core::json::Value(std::string())));
        JAGE_CHECK(ds->set("vm.sprite", jage::core::json::Value(std::string())));
        JAGE_CHECK(ds->set("vm.audio", jage::core::json::Value(std::string())));
        JAGE_CHECK(ds->set("vm.video", jage::core::json::Value(std::string())));
        bg->set_attribute("loc-sprite", "");
        wf->set_attribute("loc-font", "");
        wv->set_attribute("loc-video", "");
        JAGE_CHECK(doc.update());
        JAGE_CHECK(resolver->live_handles == 0);
        JAGE_CHECK(lbl->style().font_family.empty() && img->attribute("src").empty() && bg->style().background_image.empty());
        JAGE_CHECK(lbl->attribute("data-loc-audio").empty() && lbl->attribute("data-loc-video").empty());
        JAGE_CHECK(doc.localized_asset(*lbl, ui::LocalizedAssetKind::Font) == nullptr);
        JAGE_CHECK(doc.localized_asset(*img, ui::LocalizedAssetKind::Sprite) == nullptr);
        JAGE_CHECK(doc.localized_asset(*lbl, ui::LocalizedAssetKind::Audio) == nullptr);
        JAGE_CHECK(doc.localized_asset(*lbl, ui::LocalizedAssetKind::Video) == nullptr);
        JAGE_CHECK(messages.size() == msg_before_empty);

        // Re-bind one font and let Document destruction release it.
        JAGE_CHECK(ds->set("vm.font", jage::core::json::Value(std::string("asset/font"))));
        JAGE_CHECK(doc.update() && resolver->live_handles == 1);
    }
    JAGE_CHECK(resolver->live_handles == 0);
    // All held FontSet faces have 0 users now and drop cleanly after kFontKeptFrames.
    std::size_t dropped = 0;
    for (std::uint32_t f = 0; f <= ui::FontSet::kFontKeptFrames; ++f) dropped += fonts->drop_unheld();
    JAGE_CHECK(dropped >= 2);
    jage::core::replace_diagnostic_sink(old_sink, old_user);
}

JAGE_TEST(loc_binding, localized_asset_resolver_works_against_a_built_game_read_only_mount) {
    const jage::test::TempDir tmp("ui-loc-built-mount", false);
    const std::string root = p::normalize(tmp.child("built"));
    const std::string font_dir = ui::engine_font_directory();
    std::vector<std::uint8_t> font_en, font_de;
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Regular.ttf"), font_en));
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Bold.ttf"), font_de));

    auto tree = std::make_shared<BuiltGameTree>();
    tree->files["assets/fonts/en.ttf"] = font_en;
    tree->files["assets/fonts/de.ttf"] = font_de;
    tree->files["assets/ui/flag_en.png"] = make_tiny_png(200, 30, 30);
    tree->files["assets/ui/flag_de.png"] = make_tiny_png(30, 200, 30);
    // Built game strips raw .wav source and ships derived clip entry in cache/audio/clips.json.
    const std::map<std::string, jage::core::Sha256, std::less<>> built_clips{
        {"assets/audio/en.wav", jage::core::sha256(std::string_view("audio/en.wav"))},
        {"assets/audio/de.wav", jage::core::sha256(std::string_view("audio/de.wav"))},
    };
    tree->put_text(std::string(jage::audio::kClipTablePath), jage::audio::clip_table_json(jage::audio::ClipPolicy{}, built_clips, {}));
    tree->put_text("movies/intro_en.mp4", "ftypisom");
    tree->put_text("movies/intro_de.mp4", "ftypisom");
    tree->put_text("assets.manifest.json", R"({
        "version": 1,
        "default_licence": "proprietary",
        "entries": [
            {"id": "0000000000000101", "path": "fonts/en.ttf", "licence": "proprietary"},
            {"id": "0000000000000102", "path": "fonts/de.ttf", "licence": "proprietary"},
            {"id": "0000000000000201", "path": "ui/flag_en.png", "licence": "proprietary"},
            {"id": "0000000000000202", "path": "ui/flag_de.png", "licence": "proprietary"},
            {"id": "0000000000000301", "path": "audio/en.wav", "licence": "proprietary"},
            {"id": "0000000000000302", "path": "audio/de.wav", "licence": "proprietary"}
        ]
    })");

    p::mount(root, tree);
    auto manifest = std::make_shared<jage::assets::Manifest>();
    JAGE_CHECK(manifest->load(p::join(root, "assets.manifest.json")));

    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    auto& de = src->add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    (void)src->define("b/font", t::TermType::Font);
    (void)src->define("b/sprite", t::TermType::Image);
    (void)src->define("b/audio", t::TermType::Audio);
    (void)src->define("b/video", t::TermType::Video);
    src->table("en")->entry("b/font").value = "0000000000000101";
    src->table("de")->entry("b/font").value = "0000000000000102";
    src->table("en")->entry("b/sprite").value = "ui/flag_en.png";
    src->table("de")->entry("b/sprite").value = "ui/flag_de.png";
    src->table("en")->entry("b/audio").value = "audio/en.wav";
    src->table("de")->entry("b/audio").value = "audio/de.wav";
    src->table("en")->entry("b/video").value = "movies/intro_en.mp4";
    src->table("de")->entry("b/video").value = "movies/intro_de.mp4";

    auto mgr = std::make_shared<t::LocalizationManager>();
    mgr->add_source(src);
    JAGE_CHECK(mgr->set_language("en"));

    auto fonts = std::make_shared<ui::FontSet>();
    auto resolver = std::make_shared<ui::ProjectLocalizedAssetResolver>(manifest, root, root, fonts);

    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" loc-font="b/font" loc-audio="b/audio" loc-video="b/video"/><Image name="i" loc-sprite="b/sprite"/></UI>)"));
    doc.set_localization(mgr);
    doc.set_localized_asset_resolver(resolver);
    doc.set_size(300, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("l")->style().font_family == "loc-font-0000000000000101");
    JAGE_CHECK(doc.find("i")->attribute("src") == "jage-texture-0000000000000201" || doc.find("i")->attribute("src") == "jage-texture:0000000000000201");
    JAGE_CHECK(doc.find("i")->attribute("src") == "jage-texture:0000000000000201");
    JAGE_CHECK(doc.find("l")->attribute("data-loc-audio") == "audio/en.wav");
    JAGE_CHECK(doc.find("l")->attribute("data-loc-video") == "movies/intro_en.mp4");

    JAGE_CHECK(mgr->set_language("de") && doc.update());
    JAGE_CHECK(doc.find("l")->style().font_family == "loc-font-0000000000000102");
    JAGE_CHECK(doc.find("i")->attribute("src") == "jage-texture:0000000000000202");
    JAGE_CHECK(doc.find("l")->attribute("data-loc-audio") == "audio/de.wav");
    JAGE_CHECK(doc.find("l")->attribute("data-loc-video") == "movies/intro_de.mp4");

    // Measure hot resolve cost for manual 13.
    const auto t0 = std::chrono::steady_clock::now();
    ui::ResolvedLocalizedAsset bench_out;
    for (int k = 0; k < 2000; ++k) {
        JAGE_CHECK(ui::resolve_localized_asset_term(*mgr, *resolver, "b/sprite", ui::LocalizedAssetKind::Sprite, bench_out, nullptr, false));
    }
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 2000.0;
    std::printf("    built-mount localized asset sprite resolve: %.1f ns/call\n", ns);
    for (int k = 0; k < 50; ++k) {
        JAGE_CHECK(ui::resolve_localized_asset_term(*mgr, *resolver, "b/audio", ui::LocalizedAssetKind::Audio, bench_out, nullptr, false));
    }
    JAGE_CHECK(tree->reads_of(jage::audio::kClipTablePath) == 1);

    p::unmount(root);
}

JAGE_TEST(loc_binding, loc_attributes_set_before_attach_and_remove_then_readd_resolve_and_reacquire_fonts) {
    const jage::test::TempDir tmp("ui-loc-attach", false);
    const std::string root = tmp.path();
    const std::string font_dir = ui::engine_font_directory();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/fonts")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Regular.ttf"), p::join(root, "assets/fonts/en.ttf")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/flag_en.png"), make_tiny_png(220, 40, 40)));

    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto rec_flag = db.find_path("ui/flag_en.png");
    const auto rec_font = db.find_path("fonts/en.ttf");
    JAGE_CHECK(rec_flag && rec_font);

    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    (void)src->define("asset/font", t::TermType::Font);
    (void)src->define("asset/sprite", t::TermType::Image);
    src->table("en")->entry("asset/font").value = "fonts/en.ttf";
    src->table("en")->entry("asset/sprite").value = "ui/flag_en.png";
    auto mgr = std::make_shared<t::LocalizationManager>();
    mgr->add_source(src);
    JAGE_CHECK(mgr->set_language("en"));

    auto fonts = std::make_shared<ui::FontSet>();
    auto resolver = std::make_shared<TrackingProjectResolver>(&db, root, fonts);
    const std::string expected_family = "loc-font-" + rec_font->id.str();

    ui::Document doc;
    doc.set_localization(mgr);
    doc.set_localized_asset_resolver(resolver);
    doc.set_size(300, 200);
    JAGE_CHECK(doc.update());

    auto img = std::make_unique<ui::Element>("Image");
    img->set_name("pre_img");
    img->set_attribute("loc-sprite", "asset/sprite");
    auto lbl = std::make_unique<ui::Element>("Label");
    lbl->set_name("pre_lbl");
    lbl->set_attribute("loc-font", "asset/font");
    doc.root().add(std::move(img));
    doc.root().add(std::move(lbl));
    JAGE_CHECK(doc.update());

    ui::Element* img_ptr = doc.find("pre_img");
    ui::Element* lbl_ptr = doc.find("pre_lbl");
    JAGE_CHECK(img_ptr && lbl_ptr);
    JAGE_CHECK(img_ptr->attribute("src") == "jage-texture:" + rec_flag->id.str());
    JAGE_CHECK(lbl_ptr->style().font_family == expected_family);
    JAGE_CHECK(resolver->live_handles == 2 && fonts->find_family(expected_family) != static_cast<std::size_t>(-1));

    // Removing the label releases its font handle; once unheld faces drop, re-adding must re-acquire a live face.
    ui::ElementPtr detached = doc.root().remove(lbl_ptr);
    JAGE_CHECK(detached != nullptr && resolver->live_handles == 1);
    for (std::uint32_t f = 0; f <= ui::FontSet::kFontKeptFrames; ++f) (void)fonts->drop_unheld();
    JAGE_CHECK(fonts->find_family(expected_family) == static_cast<std::size_t>(-1));

    doc.root().add(std::move(detached));
    JAGE_CHECK(doc.update());
    lbl_ptr = doc.find("pre_lbl");
    JAGE_CHECK(lbl_ptr != nullptr && lbl_ptr->style().font_family == expected_family);
    JAGE_CHECK(resolver->live_handles == 2 && fonts->find_family(expected_family) != static_cast<std::size_t>(-1));
}

JAGE_TEST(loc_binding, localized_font_loads_off_frame_keeps_old_font_skips_unchanged_and_uses_cached_clip_table) {
    struct PoolGuard {
        bool owned = false;
        PoolGuard() {
            if (!jage::jobs::started()) {
                jage::jobs::start(2);
                owned = true;
            }
        }
        ~PoolGuard() {
            if (owned) jage::jobs::stop();
        }
    } const pool;

    const jage::test::TempDir tmp("ui-loc-async-frame", false);
    const std::string root = p::normalize(tmp.child("built"));
    const std::string font_dir = ui::engine_font_directory();
    std::vector<std::uint8_t> font_en, font_de;
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Regular.ttf"), font_en));
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Bold.ttf"), font_de));

    auto tree = std::make_shared<BuiltGameTree>();
    tree->files["assets/fonts/en.ttf"] = font_en;
    tree->files["assets/fonts/de.ttf"] = font_de;
    const std::map<std::string, jage::core::Sha256, std::less<>> built_clips{
        {"assets/audio/en.wav", jage::core::sha256(std::string_view("audio/en.wav"))},
        {"assets/audio/de.wav", jage::core::sha256(std::string_view("audio/de.wav"))},
    };
    tree->put_text(std::string(jage::audio::kClipTablePath), jage::audio::clip_table_json(jage::audio::ClipPolicy{}, built_clips, {}));
    tree->put_text("assets.manifest.json", R"({
        "version": 1,
        "default_licence": "proprietary",
        "entries": [
            {"id": "0000000000000101", "path": "fonts/en.ttf", "licence": "proprietary"},
            {"id": "0000000000000102", "path": "fonts/de.ttf", "licence": "proprietary"},
            {"id": "0000000000000301", "path": "audio/en.wav", "licence": "proprietary"},
            {"id": "0000000000000302", "path": "audio/de.wav", "licence": "proprietary"}
        ]
    })");

    p::mount(root, tree);
    struct UnblockGuard {
        std::shared_ptr<BuiltGameTree> t;
        ~UnblockGuard() { if (t) t->block_watch.store(false, std::memory_order_release); }
    } const unblock{tree};

    auto manifest = std::make_shared<jage::assets::Manifest>();
    JAGE_CHECK(manifest->load(p::join(root, "assets.manifest.json")));

    auto src = std::make_shared<t::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    auto& de = src->add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    (void)src->define("menu/title", t::TermType::Text);
    (void)src->define("menu/other", t::TermType::Text);
    (void)src->define("b/font", t::TermType::Font);
    (void)src->define("b/audio", t::TermType::Audio);
    src->table("en")->entry("menu/title").value = "Title EN";
    src->table("de")->entry("menu/title").value = "Titel DE";
    src->table("en")->entry("menu/other").value = "Other EN";
    src->table("de")->entry("menu/other").value = "Andere DE";
    src->table("en")->entry("b/font").value = "0000000000000101";
    src->table("de")->entry("b/font").value = "0000000000000102";
    src->table("en")->entry("b/audio").value = "audio/en.wav";
    src->table("de")->entry("b/audio").value = "audio/de.wav";

    auto mgr = std::make_shared<t::LocalizationManager>();
    mgr->add_source(src);
    JAGE_CHECK(mgr->set_language("en"));

    auto fonts = std::make_shared<ui::FontSet>();
    fonts->set_clock(ui::GlyphClock::Wall);
    auto resolver = std::make_shared<ui::ProjectLocalizedAssetResolver>(manifest, root, root, fonts);
    const std::uint64_t main_tid = p::current_thread_id();

    {
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" loc="menu/title" loc-font="b/font" loc-audio="b/audio"/><Label name="other" loc="menu/title"/></UI>)"));
        doc.set_localization(mgr);
        doc.set_localized_asset_resolver(resolver);
        doc.set_size(300, 200);

        jage::core::reset_frame_load_waits();
        const jage::core::FrameThread frame("loc-async-test");
        (void)doc.update();
        {
            const jage::test::HangDeadline wait(60);
            while (doc.find("l")->style().font_family != "loc-font-0000000000000101" && wait.open()) {
                p::sleep_ns(1'000'000);
                (void)doc.update();
            }
        }
        JAGE_CHECK(doc.find("l")->style().font_family == "loc-font-0000000000000101");
        JAGE_CHECK(doc.find("l")->attribute("data-loc-audio") == "audio/en.wav");
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        JAGE_CHECK(tree->reads_of("assets/fonts/en.ttf") == 1);
        JAGE_CHECK(tree->reads_of(jage::audio::kClipTablePath) == 1);

        // Setting loc to the same value or changing another element's loc must not re-read fonts or clips.json.
        doc.find("l")->set_attribute("loc", "menu/title");
        (void)doc.update();
        doc.find("other")->set_attribute("loc", "menu/other");
        (void)doc.update();
        JAGE_CHECK(doc.find("other")->text() == "Other EN");
        JAGE_CHECK(tree->reads_of("assets/fonts/en.ttf") == 1);
        JAGE_CHECK(tree->reads_of(jage::audio::kClipTablePath) == 1);

        // Change language to de while blocking de.ttf on the background worker: frame thread stays unblocked and keeps en font until ready.
        tree->watch_rel = "assets/fonts/de.ttf";
        tree->watch_started.store(false, std::memory_order_release);
        tree->block_watch.store(true, std::memory_order_release);
        JAGE_CHECK(mgr->set_language("de"));
        (void)doc.update();
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        JAGE_CHECK(doc.find("l")->style().font_family == "loc-font-0000000000000101");
        JAGE_CHECK(doc.find("l")->attribute("data-loc-audio") == "audio/de.wav");
        {
            const jage::test::HangDeadline wait(60);
            while (!tree->watch_started.load(std::memory_order_acquire) && wait.open()) p::sleep_ns(1'000'000);
        }
        JAGE_CHECK(tree->watch_started.load(std::memory_order_acquire));
        JAGE_CHECK(tree->watched_read_thread.load(std::memory_order_acquire) != main_tid);

        tree->block_watch.store(false, std::memory_order_release);
        {
            const jage::test::HangDeadline wait(60);
            while (doc.find("l")->style().font_family != "loc-font-0000000000000102" && wait.open()) {
                p::sleep_ns(1'000'000);
                (void)doc.update();
            }
        }
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        JAGE_CHECK(doc.find("l")->style().font_family == "loc-font-0000000000000102");
        JAGE_CHECK(fonts->find_family("loc-font-0000000000000102") != static_cast<std::size_t>(-1));
        JAGE_CHECK(tree->reads_of("assets/fonts/de.ttf") == 1);
        JAGE_CHECK(tree->reads_of(jage::audio::kClipTablePath) == 1);
    }
    {
        const jage::test::HangDeadline wait(60);
        while (resolver->has_pending_loads() && wait.open()) p::sleep_ns(1'000'000);
    }
    (void)resolver->poll_pending_loads();
    p::unmount(root);
}

JAGE_TEST(loc_tools, scan_and_rename_cover_localized_asset_markup_attributes) {
    const jage::test::TempDir tmp("ui-loc-asset-scan");
    const std::string markup = tmp.child("hud.uxml");
    JAGE_CHECK(p::write_text(markup, R"(<UI><Label loc="ui/title" loc-font="ui/font" loc-audio="ui/sfx" loc-video="ui/movie"/><Image loc-sprite="ui/flag"/></UI>)"));
    t::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    (void)src.define("ui/title", t::TermType::Text);
    (void)src.define("ui/font", t::TermType::Font);
    (void)src.define("ui/flag", t::TermType::Image);
    (void)src.define("ui/sfx", t::TermType::Audio);
    (void)src.define("ui/movie", t::TermType::Video);
    const std::vector<std::string> paths{tmp.path()};
    const ui::UsageReport report = ui::scan_usages(src, paths);
    JAGE_CHECK(report.missing.empty() && report.unused.empty() && report.usages.size() == 5);
    std::string error;
    const std::vector<std::string> changed = ui::rename_term(src, "ui/flag", "ui/banner", paths, error);
    JAGE_CHECK(error.empty() && changed.size() == 1);
    std::string rewritten;
    JAGE_CHECK(p::read_text(markup, rewritten) && rewritten.find(R"(loc-sprite="ui/banner")") != std::string::npos);
}
