// The words of markup and stylesheets: the tables, the parsers that read them, the files a code editor reads and `jage ui check` (manual 13).
#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "jage/core/code_files.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/check.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/stylesheet.hpp"
#include "jage/ui/vocabulary.hpp"

namespace core = jage::core;
namespace platform = jage::platform;
namespace ui = jage::ui;

namespace {

// whether the value is taken and nothing in it is idle
bool takes(std::string_view property, std::string_view value) {
    ui::CompiledDeclaration out;
    ui::CompiledExtras extras;
    std::vector<std::string> strings;
    std::vector<std::vector<ui::Transition>> transitions;
    std::string note;
    return ui::compile_declaration(property, value, false, out, strings, transitions, &note, &extras) && note.empty();
}

// the keywords in a syntax: what is neither a type such as <length>, a function nor a sign
std::vector<std::string> keywords(std::string_view syntax) {
    std::vector<std::string> out;
    std::string word;
    int type = 0;
    for (std::size_t i = 0; i <= syntax.size(); ++i) {
        const char c = i < syntax.size() ? syntax[i] : ' ';
        if (c == '<') ++type;
        const bool letter = type == 0 && ((c >= 'a' && c <= 'z') || c == '-');
        if (letter) word.push_back(c);
        else { if (!word.empty() && c != '(') out.push_back(word); word.clear(); }
        if (c == '>') { --type; if (syntax.substr(i + 1).starts_with("fr")) i += 2; }  // <number>fr
    }
    return out;
}

std::string file_text(std::string_view path) {
    for (const core::CodeFile& f : core::code_files()) if (f.path == path) { std::string out; f.write(out); return out; }
    return {};
}

const std::string* attribute_of(const ui::MarkupTag& tag, std::string_view name) {
    const ui::MarkupAttribute* a = tag.attribute(name);
    return a != nullptr ? &a->value : nullptr;
}

struct Project {
    jage::test::TempDir dir{"ui-check"};
    Project() { write("project.json", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"check\"}\n"); }
    void write(const std::string& file, std::string_view text) {
        const std::string path = dir.child(file);
        JAGE_CHECK(platform::create_directories(std::string(platform::parent_path(path))) && platform::write_text(path, text));
    }
    // "file:line:column severity kind", one per finding
    std::vector<std::string> found(std::string_view path = {}) {
        ui::UiCheck check;
        std::string error;
        const bool ok = ui::check_ui(path.empty() ? dir.path() : dir.child(path), check, error);
        JAGE_CHECK(ok);
        if (!ok) std::printf("  %s\n", error.c_str());
        std::vector<std::string> out;
        for (const ui::UiFinding& f : check.findings) {
            out.push_back(f.file + ":" + std::to_string(f.place.line) + ":" + std::to_string(f.place.column) + " " + (f.warning ? "warning " : "error ") + std::string(ui::issue_kind_name(f.kind)));
            messages[out.back()] = f.message;
        }
        return out;
    }
    std::map<std::string, std::string> messages;
    bool only(std::string_view path, const std::vector<std::string>& expected) {
        const std::vector<std::string> got = found(path);
        if (got == expected) return true;
        for (const std::string& g : got) std::printf("  found %s: %s\n", g.c_str(), messages[g].c_str());
        return false;
    }
};

}  // namespace

JAGE_TEST(vocabulary, every_word_a_screen_takes_has_a_description) {
    for (const ui::PropertyInfo& p : ui::properties()) {
        JAGE_CHECK(!p.description.empty() && !p.syntax.empty());
        for (const ui::WordValue& w : p.words) JAGE_CHECK(!w.name.empty() && !w.description.empty());
    }
    for (const ui::AttributeInfo& a : ui::attributes()) {
        JAGE_CHECK(!a.description.empty());
        for (const ui::WordValue& w : a.words) JAGE_CHECK(!w.description.empty());
        JAGE_CHECK((a.kind == ui::AttributeKind::Word || a.kind == ui::AttributeKind::OpenWord) == !a.words.empty());
        std::string_view rest = a.elements;
        while (!rest.empty()) {
            const std::string_view one = rest.substr(0, rest.find(' '));
            JAGE_CHECK(one == "UI" || one == "Style" || ui::element_type_info(one) != nullptr);
            rest.remove_prefix(std::min(one.size() + 1, rest.size()));
        }
    }
    for (const ui::ElementTypeInfo& t : ui::element_types()) JAGE_CHECK(!t.description.empty());
    for (const ui::WordValue& w : ui::pseudo_classes()) JAGE_CHECK(!w.description.empty());
    for (const ui::MediaFeatureInfo& m : ui::media_features()) JAGE_CHECK(!m.values.empty() && !m.description.empty());
}

JAGE_TEST(vocabulary, the_parser_takes_every_keyword_of_a_property_and_no_other) {
    const std::map<std::string_view, std::string_view> before = {{"transition", "opacity 1s "}};
    for (const ui::PropertyInfo& p : ui::properties()) {
        const auto lead = before.find(p.name);
        for (const ui::WordValue& w : p.words) {
            const std::string value = (lead != before.end() && w.name != "none" ? std::string(lead->second) : std::string()) + std::string(w.name) + (w.name == "span" ? " 2" : "");
            const bool taken = takes(p.name, value);
            if (!taken) std::printf("  %s: %s\n", std::string(p.name).c_str(), value.c_str());
            JAGE_CHECK(taken);
        }
        for (const std::string& k : keywords(p.syntax)) {
            const bool listed = k == "inset" || std::ranges::find(p.words, k, &ui::WordValue::name) != p.words.end();
            if (!listed) std::printf("  the syntax of %s names %s, which is not among its words\n", std::string(p.name).c_str(), k.c_str());
            JAGE_CHECK(listed);
        }
        if (p.syntax.find('<') == std::string_view::npos) JAGE_CHECK(!takes(p.name, "no-such-word"));
        JAGE_CHECK(takes(p.name, "inherit") == p.takes_inherit || p.syntax.find("<string>") != std::string_view::npos);
    }
    JAGE_CHECK(takes("cursor", "Pointer") && takes("lang", "de") && takes("transition", "opacity 1s, color 0.2s ease-in") && !takes("transition", "opacity 1s, colr 1s") && !takes("transition", "all 1s"));
    for (const ui::ColorName& c : ui::color_names()) JAGE_CHECK(takes("color", c.name));
    JAGE_CHECK(takes("color", "transparent") && !takes("color", "no-such-word"));
}

JAGE_TEST(vocabulary, a_stylesheet_takes_every_state_and_every_condition_of_the_tables) {
    std::string sheet;
    for (const ui::WordValue& w : ui::pseudo_classes()) sheet += "Label:" + std::string(w.name) + " { color: red; }\n";
    const std::map<std::string_view, std::string_view> values = {{"profile", "handheld"}, {"platform", "linux"}, {"size", "compact"}, {"locale", "de"}, {"dir", "rtl"}, {"direction", "ltr"}, {"safe-area", "inset"}};
    for (const ui::MediaFeatureInfo& m : ui::media_features()) {
        const auto value = values.find(m.name);
        sheet += "@media (" + std::string(m.name) + ": " + std::string(value != values.end() ? value->second : "600px") + ") { Label { color: red; } }\n";
    }
    ui::Stylesheet parsed;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(parsed.parse(sheet, issues) && issues.empty());
    for (const ui::StyleIssue& i : issues) std::printf("  %d: %s\n", i.line, i.message.c_str());
}

JAGE_TEST(vocabulary, an_issue_has_the_line_and_the_column_of_its_word) {
    const std::string_view sheet = "/* two\n   lines */ .a {\n  color: red;\n  /* \xC3\xA4 */ colour: red;\n  width: wide;\n}\n.b:hver, .c { color: red }\n@media (heigth: 3px) { .d { color: red } }\n";
    ui::Stylesheet parsed;
    std::vector<ui::StyleIssue> issues;
    std::vector<ui::SheetSelector> selectors;
    (void)parsed.parse(sheet, issues, "s.uss", &selectors);
    struct Expected { int line, column; ui::IssueKind kind; std::string_view property; };
    const std::vector<Expected> expected = {{4, 11, ui::IssueKind::Property, "colour"}, {5, 10, ui::IssueKind::Value, "width"}, {7, 3, ui::IssueKind::Selector, ""}, {8, 1, ui::IssueKind::Syntax, ""}};
    JAGE_CHECK(issues.size() == expected.size());
    for (std::size_t i = 0; i < std::min(issues.size(), expected.size()); ++i) {
        const bool same = issues[i].line == expected[i].line && issues[i].column == expected[i].column && issues[i].kind == expected[i].kind && issues[i].property == expected[i].property;
        if (!same) std::printf("  %d:%d %s\n", issues[i].line, issues[i].column, issues[i].message.c_str());
        JAGE_CHECK(same);
    }
    JAGE_CHECK(selectors.size() == 2 && ui::sheet_place(sheet, selectors[0].at[0]).line == 2 && ui::sheet_place(sheet, selectors[0].at[0]).column == 13);

    const std::string_view markup = "<UI>\n  <!-- a\n b --> <Buton text=\"&quot;\"/>\n  <InputGlyph glyph=\"key/e key/nothing\"/>\n</UI>\n";
    ui::MarkupDocument doc;
    std::vector<ui::MarkupTag> tags;
    JAGE_CHECK(ui::parse_markup(markup, doc, "m.xml", &tags) && doc.issues.size() == 2 && tags.size() == 3);
    JAGE_CHECK(doc.issues[0].line == 3 && doc.issues[0].column == 9 && doc.issues[0].kind == ui::IssueKind::Element);
    JAGE_CHECK(doc.issues[1].line == 4 && doc.issues[1].column == 28 && doc.issues[1].kind == ui::IssueKind::Value);
    JAGE_CHECK(tags[1].type == "Buton" && tags[1].parent == 0 && tags[1].attribute("text")->value == "\"");
}

JAGE_TEST(code_files, the_schema_has_every_element_attribute_and_word_and_no_other) {
    for (const std::string_view path : {"ui/jage-ui.xsd", "ui/jage-ui-plain.xsd"}) {
        const std::string schema = file_text(path);
        ui::MarkupDocument doc;
        std::vector<ui::MarkupTag> tags;
        JAGE_CHECK(!schema.empty() && ui::parse_markup(schema, doc, path, &tags) && !tags.empty());
        // the attributes and words of each type, and where a tag stands
        std::map<std::string, std::set<std::string>> attributes, words;
        std::set<std::string> elements;
        const auto owner = [&](int at) {
            while (at >= 0) {
                const ui::MarkupTag& t = tags[static_cast<std::size_t>(at)];
                if (t.type == "complexType" || t.type == "attributeGroup" || t.type == "simpleType") if (const std::string* name = attribute_of(t, "name")) return *name;
                at = t.parent;
            }
            return std::string();
        };
        for (const ui::MarkupTag& t : tags) {
            const std::string* name = attribute_of(t, "name");
            if (t.type == "element") { JAGE_CHECK(name != nullptr); elements.insert(*name); }
            if (t.type == "attribute") attributes[owner(t.parent)].insert(*name);
            if (t.type == "enumeration") words[owner(t.parent)].insert(*attribute_of(t, "value"));
            if (t.type == "attribute" || t.type == "enumeration") {
                const std::string* type = attribute_of(t, "type");
                JAGE_CHECK(type == nullptr || type->starts_with("xs:") || std::ranges::any_of(tags, [&](const ui::MarkupTag& d) { const std::string* n = attribute_of(d, "name"); return d.type == "simpleType" && n != nullptr && *n == *type; }));
            }
        }
        std::set<std::string> expected = {"UI", "UXML", "Style"};
        for (const ui::ElementTypeInfo& t : ui::element_types()) expected.insert(std::string(t.type));
        JAGE_CHECK(elements == expected);
        for (const std::string& element : elements) {
            std::set<std::string> has = attributes[element == "UI" || element == "UXML" ? std::string("Page") : element], wants;
            if (element != "UI" && element != "UXML" && element != "Style") has.insert(attributes["every-element"].begin(), attributes["every-element"].end());
            for (const ui::AttributeInfo& a : ui::attributes()) if (ui::attribute_applies(a, element == "UXML" ? "UI" : element)) wants.insert(std::string(a.name));
            if (has != wants) std::printf("  %s: %zu attributes in the schema, %zu in the table\n", element.c_str(), has.size(), wants.size());
            JAGE_CHECK(has == wants);
        }
        for (const ui::AttributeInfo& a : ui::attributes()) {
            const std::string type = a.kind == ui::AttributeKind::Boolean ? "boolean" : a.kind == ui::AttributeKind::Device ? "device" : a.kind == ui::AttributeKind::Glyphs ? "glyph" : std::string(a.name);
            std::set<std::string> wants;
            for (const ui::WordValue& w : ui::attribute_words(a)) wants.insert(std::string(w.name));
            if (!wants.empty()) JAGE_CHECK(words[type] == wants);
        }
    }
    // the runtime reads an element's attributes by the names of the table
    JAGE_CHECK(file_text("ui/jage-ui.xsd").find("targetNamespace=\"urn:jage:ui\"") != std::string::npos && file_text("ui/jage-ui-plain.xsd").find("urn:jage:ui") == std::string::npos);
    JAGE_CHECK(file_text("ui/catalog.xml").find("<uri name=\"urn:jage:ui\" uri=\"jage-ui.xsd\"/>") != std::string::npos);
}

JAGE_TEST(code_files, the_style_data_has_every_property_and_state_and_no_other) {
    core::json::Value data;
    core::json::ParseError error;
    JAGE_CHECK(core::json::parse(file_text("ui/uss.css-data.json"), data, error) && data.find("version") != nullptr && data.find("version")->as_double() == 1.1);
    const auto names = [&](std::string_view key) {
        std::vector<std::string> out;
        const core::json::Value* rows = data.find(key);
        JAGE_CHECK(rows != nullptr && rows->type() == core::json::Type::Array);
        if (rows != nullptr) for (const core::json::Value& row : rows->as_array()) {
            JAGE_CHECK(row.find("name") != nullptr && row.find("description") != nullptr && !row.find("description")->as_string().empty());
            out.push_back(row.find("name")->as_string());
        }
        return out;
    };
    std::vector<std::string> properties, states;
    for (const std::string_view p : ui::known_properties()) properties.emplace_back(p);
    for (const ui::WordValue& w : ui::pseudo_classes()) states.push_back(":" + std::string(w.name));
    JAGE_CHECK(names("properties") == properties && names("pseudoClasses") == states);
    for (const core::json::Value& row : data.find("properties")->as_array()) {
        const ui::PropertyInfo* p = ui::property_info(row.find("name")->as_string());
        JAGE_CHECK(p != nullptr && row.find("syntax") != nullptr && row.find("syntax")->as_string() == p->syntax);
        const core::json::Value* values = row.find("values");
        const auto offers = [&](std::string_view word) { return values != nullptr && std::ranges::any_of(values->as_array(), [&](const core::json::Value& v) { return v.find("name")->as_string() == word; }); };
        for (const ui::WordValue& w : p->words) JAGE_CHECK(offers(w.name));
        JAGE_CHECK(offers("inherit") == p->takes_inherit);
    }
}

JAGE_TEST(code_files, the_files_are_the_same_bytes_on_every_system) {
    std::uint64_t hash = core::fnv1a64("code files");
    for (const core::CodeFile& f : core::code_files()) {
        std::string first, again = "what stood there before";
        f.write(first);
        f.write(again);
        JAGE_CHECK(first == again && first.ends_with("\n") && first.find('\r') == std::string::npos && first.find(platform::current_directory()) == std::string::npos);
        hash = core::hash_combine(core::hash_combine(hash, core::fnv1a64(f.path)), core::fnv1a64(first));
    }
    constexpr std::uint64_t kBytes = 0xE7E1FF6F5D6F8CCDull;  // of all files together; a change to the vocabulary changes it on every system alike
    if (hash != kBytes) std::printf("  the files for code editors changed: kBytes is 0x%016llXull now\n", static_cast<unsigned long long>(hash));
    JAGE_CHECK(hash == kBytes);
}

JAGE_TEST(check, planted_mistakes_are_named_with_their_places) {
    Project p;
    p.write("assets/ui/hud.uss", ".plate { color: red; }\n");
    p.write("assets/ui/hud.xml",
            "<UI xmlns=\"urn:jage:ui\">\n"
            "  <Style src=\"hud.uss\"/>\n"
            "  <Buton text=\"x\"/>\n"
            "  <Label txt=\"x\" class=\"plate plat\"/>\n"
            "  <Label choices=\"a\"/>\n"
            "  <ScrollView mode=\"sideways\" style=\"width: 3px; colour: red; height: tall\"/>\n"
            "  <Toggle checked=\"yes\"/>\n"
            "  <Label loc=\"hud.title\"/>\n"
            "  <Label data-slot=\"3\"><Button/></Label>\n"
            "</UI>\n");
    JAGE_CHECK(p.only("assets/ui/hud.xml", {"assets/ui/hud.xml:3:4 error element", "assets/ui/hud.xml:4:10 error attribute", "assets/ui/hud.xml:4:31 error class", "assets/ui/hud.xml:5:10 error attribute", "assets/ui/hud.xml:6:21 error value",
                                            "assets/ui/hud.xml:6:50 error property", "assets/ui/hud.xml:6:71 error value", "assets/ui/hud.xml:7:20 error value", "assets/ui/hud.xml:8:15 error term", "assets/ui/hud.xml:9:25 error element"}));
    JAGE_CHECK(p.messages["assets/ui/hud.xml:3:4 error element"] == "there is no element Buton (did you mean Button?)");
    JAGE_CHECK(p.messages["assets/ui/hud.xml:4:10 error attribute"] == "Label has no attribute txt (did you mean text?)");
    JAGE_CHECK(p.messages["assets/ui/hud.xml:5:10 error attribute"] == "Label has no attribute choices, which belongs to Dropdown");
    JAGE_CHECK(p.messages["assets/ui/hud.xml:6:50 error property"] == "there is no property colour (did you mean color?)");
    p.write("assets/ui/hud.uss", ".plate { color: red; }\n\n.plate Buton {\n  display: block;\n  border-style: solid;\n}\n");
    p.write("assets/ui/hud.xml", "<UI/>\n");
    JAGE_CHECK(p.only("assets/ui/hud.uss", {"assets/ui/hud.uss:3:8 error element", "assets/ui/hud.uss:4:12 error value", "assets/ui/hud.uss:5:3 error property"}));
    JAGE_CHECK(p.messages["assets/ui/hud.uss:4:12 error value"] == "display does not take \"block\"; it takes flex | grid | none");
}

JAGE_TEST(check, a_word_the_code_names_is_a_warning_with_the_place_in_the_code) {
    Project p;
    p.write("assets/ui/hud.xml", "<UI>\n  <Label class=\"slot row-3 other\" loc=\"quest.done\" slot-kind=\"a\"/>\n  <Label class=\"commented\" loc=\"quest.lost\"/>\n</UI>\n");
    p.write("source/Hud.cs", "// \"commented\" and \"quest.lost\"\nclass Hud {\n  void A() { Find(\".slot\"); Add($\"row-{i}\"); }\n  const string Key = \"quest.done\";\n  /* \"commented\" */ string b = E.GetAttribute(\"slot-kind\") + '\"' + @\"other\"\"\";\n}\n");
    p.write("localization/source.json", "{\"format\": \"jage-localization\", \"version\": 1, \"name\": \"default\", \"case_insensitive\": false, \"missing_policy\": \"fallback\", \"base_language\": \"en\", \"languages\": [], \"terms\": {\"quest.open\": {\"type\": \"text\"}}}\n");
    JAGE_CHECK(p.only({}, {"assets/ui/hud.xml:2:17 warning class", "assets/ui/hud.xml:2:22 warning class", "assets/ui/hud.xml:2:28 error class", "assets/ui/hud.xml:2:40 warning term", "assets/ui/hud.xml:2:52 warning attribute",
                           "assets/ui/hud.xml:3:17 error class", "assets/ui/hud.xml:3:33 error term"}));
    JAGE_CHECK(p.messages["assets/ui/hud.xml:2:17 warning class"] == "no stylesheet defines the class slot; source/Hud.cs:3 names it");
    JAGE_CHECK(p.messages["assets/ui/hud.xml:2:40 warning term"].ends_with("; source/Hud.cs:4 names it"));
}

JAGE_TEST(check, the_words_of_the_engine_and_of_every_table_and_sheet_are_known) {
    Project p;
    p.write("assets/ui/hud.xml", "<UI><Button class=\"jage-scroll__track mine\" loc=\"menu.play\"/><Dropdown loc-choices=\"menu.play, menu.quit\"/></UI>\n");
    p.write("assets/looks/all.uss", ".mine { color: red; }\n.jage-scroll__track { color: red; }\n");
    p.write("localization/menus/source.json", "{\"format\": \"jage-localization\", \"version\": 1, \"name\": \"menus\", \"case_insensitive\": false, \"missing_policy\": \"fallback\", \"base_language\": \"en\", \"languages\": [], \"terms\": {\"menu.play\": {\"type\": \"text\"}, \"menu.quit\": {\"type\": \"text\"}}}\n");
    JAGE_CHECK(p.only({}, {}));
}

JAGE_TEST(check, it_says_what_only_the_loaded_document_finds) {
    Project p;
    p.write("assets/ui/hud.uss", ":root { --edge: solid; }\n.a {\n  width: var(--edge);\n}\n");
    p.write("assets/ui/hud.xml", "<UI>\n  <Style src=\"hud.uss\"/>\n  <Style src=\"gone.uss\"/>\n  <Label class=\"a\"/>\n  <Credits src=\"gone.json\"/>\n  <Template name=\"t\"/>\n  <Template name=\"t\"/>\n  <Instance template=\"u\"/>\n</UI>\n");
    JAGE_CHECK(p.only("assets/ui/hud.xml", {"assets/ui/hud.uss:3:3 error value", "assets/ui/hud.xml:3:15 error file", "assets/ui/hud.xml:5:17 error file", "assets/ui/hud.xml:7:19 error value", "assets/ui/hud.xml:8:23 error value"}));
    p.write("assets/ui/hud.xml", "<UI>\n  <Label>\n</UI>\n");
    JAGE_CHECK(p.only("assets/ui/hud.xml", {"assets/ui/hud.xml:3:1 error syntax"}));
}

// What the check says beside a fault of the syntax is all `jage ui validate` says, with the places.
JAGE_TEST(check, it_says_everything_the_parsers_say) {
    const std::pair<const char*, const char*> files[] = {
        {"assets/a.xml", "<UI>\n  <Lable/>\n  <Label name=\"a.b\"/>\n  <Label>\n</UI>\n"},
        {"assets/b.xml", "<UI>\n  <Button name=\"x\"/>\n  <Button name=\"x\"/>\n  <InputGlyph glyph=\"key/nothing\"/>\n  <Instance template=\"t\"/>\n</UI>\n"},
        {"assets/c.xml", "<UI>\n  <Buton text=\"&nothing;\"/>\n"},
        {"assets/d.uss", ".a:hver { color: red; }\n@import \"x.uss\";\n.b { colour: red; cursor: grabb; }\n.c { transition: colr 1s;\n  background-slice: -1;\n  width }\n"},
    };
    for (const auto& [file, text] : files) {
        Project p;
        p.write(file, text);
        const std::vector<ui::MarkupIssue> says = ui::ui_text_issues(file, text);
        const std::vector<std::string> found = p.found();
        JAGE_CHECK(!says.empty() && found.size() >= says.size());
        for (const ui::MarkupIssue& i : says) {
            const std::string at = std::string(file) + ":" + std::to_string(i.line) + ":" + std::to_string(i.column) + " ";
            const bool told = std::ranges::any_of(found, [&](const std::string& f) { return f.starts_with(at); });
            if (!told) std::printf("  %s%s\n", at.c_str(), i.message.c_str());
            JAGE_CHECK(told);
        }
    }
}

JAGE_TEST(check, a_class_is_known_from_every_way_the_code_names_it) {
    Project p;
    p.write("assets/hud.xml", "<UI><Label class=\"total slot active idle\n    gone\"/></UI>\n");
    p.write("source/Hud.cs", "class Hud { void A() { Find(\"score.total\"); Find(\"Label.slot\"); Add($\"{(on ? \"active\" : \"idle\")}\"); } }\n");
    JAGE_CHECK(p.only({}, {"assets/hud.xml:1:19 warning class", "assets/hud.xml:1:25 warning class", "assets/hud.xml:1:30 warning class", "assets/hud.xml:1:37 warning class", "assets/hud.xml:2:5 error class"}));
    // the engine reads the classes between any white space, as the check does
    ui::MarkupDocument doc;
    JAGE_CHECK(ui::parse_markup("<UI><Label class=\"a\n\tb  c\"/></UI>", doc) && doc.root->child_count() == 1 && doc.root->child(0)->has_class("a") && doc.root->child(0)->has_class("b") && doc.root->child(0)->has_class("c"));
}

JAGE_TEST(check, a_file_outside_a_project_is_checked_with_what_stands_beside_it) {
    const jage::test::TempDir dir("ui-check-alone", false);
    const auto write = [&](const std::string& file, std::string_view text) {
        JAGE_CHECK(platform::create_directories(std::string(platform::parent_path(dir.child(file)))) && platform::write_text(dir.child(file), text));
    };
    write("a.xml", "<UI><Style src=\"looks/a.uss\"/><Label class=\"named beside deep\"/><NumberField max-length=\"3\" placeholder=\"x\"/></UI>\n");
    write("looks/a.uss", ".named { color: red; }\n");
    write("b.uss", ".beside { color: red; }\n");
    write("other/c.uss", ".deep { color: red; }\n");
    ui::UiCheck found;
    std::string error;
    JAGE_CHECK(ui::check_ui(dir.child("a.xml"), found, error) && found.findings.size() == 1 && found.findings[0].message.find("the class deep") != std::string::npos);
    for (const ui::UiFinding& f : found.findings) std::printf("  %s\n", f.message.c_str());
}

JAGE_TEST(check, markup_is_known_by_its_first_element) {
    for (const char* text : {"<UI/>", "<?xml version=\"1.0\"?>\n<!-- <rows> -->\n<UI xmlns=\"urn:jage:ui\">", "<x:UXML xmlns:x=\"y\">", "<VisualElement/>", "<UI\n>"}) JAGE_CHECK(ui::is_markup("a.xml", text));
    for (const char* text : {"", "<rows><UI/></rows>", "<UISettings/>", "<x:UIConfig/>", "<!-- <UI/> --><rows/>", "<!-- <UI/>", "<"}) JAGE_CHECK(!ui::is_markup("a.xml", text));
    JAGE_CHECK(ui::is_markup("a.UXML", "") && !ui::is_markup("a.uss", "<UI/>"));
}
