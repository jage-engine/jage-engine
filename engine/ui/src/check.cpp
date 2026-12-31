#include "jage/ui/check.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "jage/assets/packages.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/stylesheet.hpp"
#include "jage/ui/vocabulary.hpp"

namespace jage::ui {

constinit core::Registry<EngineWords> engine_words_registry{"engine words", "ui", [](const EngineWords& w) noexcept { return w.name; }};

namespace {

JAGE_ENGINE_WORDS("ui/default.uss", Sheet, [] { return default_stylesheet(); });

bool ends_with_any(std::string_view name, std::initializer_list<std::string_view> endings) {
    return std::ranges::any_of(endings, [&](std::string_view e) { return name.ends_with(e); });
}
bool is_sheet(std::string_view file) { return file.ends_with(".uss"); }
bool known_element(std::string_view type) { return type == "UI" || type == "UXML" || type == "Style" || element_type_info(type) != nullptr; }

// every file below a folder, relative to it, in one order on every system; without `deep` those in it alone
void files_below(const std::string& folder, const std::string& below, const std::function<void(const std::string&)>& visit, bool deep = true) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(platform::join(folder, below), entries)) return;
    std::ranges::sort(entries, {}, &platform::FileInfo::name);
    for (const platform::FileInfo& e : entries) {
        if (e.name.starts_with(".") || e.link) continue;
        const std::string at = below.empty() ? e.name : below + "/" + e.name;
        if (!e.directory) visit(at);
        else if (deep && !(below.empty() && (e.name == "cache" || e.name == "build"))) files_below(folder, at, visit);
    }
}

struct Place { std::string file; int line = 0; };

// What the project and the engine define, and what the project's code names.
struct Words {
    std::set<std::string, std::less<>> classes;
    std::vector<std::string_view> class_names;
    std::vector<text::LocalizationSource> tables;
    std::vector<std::string_view> term_names;
    bool project_has_tables = false;
    std::map<std::string, Place, std::less<>> code, code_beginnings;

    void add_sheet(std::string_view text) {
        Stylesheet sheet;
        std::vector<StyleIssue> issues;
        std::vector<SheetSelector> selectors;
        (void)sheet.parse(text, issues, {}, &selectors);
        for (const SheetSelector& s : selectors) for (const SimpleSelector& p : s.selector.parts) classes.insert(p.classes.begin(), p.classes.end());
    }
    void add_code(std::string_view text, const std::string& file) {
        for (CodeWord& w : code_words(text)) (w.begins ? code_beginnings : code).try_emplace(std::move(w.text), Place{file, w.line});
    }
    [[nodiscard]] bool has_term(std::string_view key) const {
        return std::ranges::any_of(tables, [&](const text::LocalizationSource& t) { return t.term(key) != nullptr; });
    }
    [[nodiscard]] const Place* named_in_code(std::string_view word) const {
        if (const auto it = code.find(word); it != code.end()) return &it->second;
        for (const auto& [begin, place] : code_beginnings) if (word.size() > begin.size() && word.starts_with(begin)) return &place;
        return nullptr;
    }
};

std::string nearest(std::string_view word, std::span<const std::string_view> known) {
    const std::string near = core::nearest_name(word, known);
    return near.empty() ? std::string() : " (did you mean " + near + "?)";
}

struct Checker {
    std::string root;           // absolute
    std::string own;            // the folder of `root` whose files the game loads: assets of a project, else empty
    bool alone = false;         // one file outside a project: what stands beside it is all there is to know
    platform::ResolvedRoot files;
    std::vector<assets::GamePackage> packages;
    Words words;
    std::map<std::string, std::string> texts;  // by path below `root`
    std::vector<UiFinding>& findings;
    // a finding as the parsers and the document say it, so that one mistake is told once
    std::set<std::tuple<std::string, int, std::string>> told;

    Checker(std::string folder, std::vector<UiFinding>& out) : root(std::move(folder)), files(root), findings(out) {}

    void add(const std::string& file, TextPlace place, IssueKind kind, std::string message, bool warning = false) {
        findings.push_back(UiFinding{file, place, warning, kind, std::move(message)});
    }
    // a word nobody defines: a mistake, unless the project's code names it too
    void unknown(const std::string& file, TextPlace place, IssueKind kind, std::string message, const Place* code) {
        if (code != nullptr) message += "; " + code->file + ":" + std::to_string(code->line) + " names it";
        add(file, place, kind, std::move(message), code != nullptr);
    }

    [[nodiscard]] const std::string* text_of(const std::string& file) {
        if (const auto it = texts.find(file); it != texts.end()) return &it->second;
        std::string full, error, text;
        if (!files.inside(file, full, error) || !platform::read_text(full, text)) return nullptr;
        return &texts.emplace(file, std::move(text)).first->second;
    }
    // the file a markup or a stylesheet names, below `root`; empty when it lies in a package or nowhere
    [[nodiscard]] std::string named_file(const std::string& from, std::string_view src) const {
        const std::string path(src);
        const std::string at = path.starts_with("asset:") ? (own.empty() ? path.substr(6) : own + "/" + path.substr(6)) : platform::join(std::string(platform::parent_path(from)), path);
        return platform::normalize(at);
    }
    bool read_named(const std::string& from, std::string_view src, std::string& out) {
        const std::string file = named_file(from, src);
        if (const std::string* text = text_of(file)) { out = *text; return true; }
        const std::string_view below = own.empty() ? std::string_view(file) : file.starts_with(own + "/") ? std::string_view(file).substr(own.size() + 1) : std::string_view();
        for (const assets::GamePackage& p : packages)
            if (!p.prefix.empty() && below.starts_with(p.prefix + "/") && platform::read_text(platform::join(p.assets, below.substr(p.prefix.size() + 1)), out)) return true;
        return false;
    }

    void learn();
    void check_sheet(const std::string& file);
    void check_markup(const std::string& file);
    void check_attribute(const std::string& file, std::string_view source, const MarkupTag& tag, const MarkupAttribute& attribute);
    void check_inline(const std::string& file, std::string_view source, const MarkupAttribute& attribute);
    void check_declaration(const std::string& file, TextPlace name, TextPlace value, std::string_view property, std::string_view text);
    void check_document(const std::string& file, std::string_view source, const std::vector<MarkupTag>& tags);
};

void Checker::learn() {
    for (const EngineWords& w : engine_words_registry.all()) {
        if (w.kind == EngineWords::Kind::Sheet) { words.add_sheet(w.text()); continue; }
        core::json::Value data;
        core::json::ParseError problem;
        std::string error;
        text::LocalizationSource table;
        if (core::json::parse(w.text(), data, problem) && table.from_json(data, error)) words.tables.push_back(std::move(table));
    }
    const auto learn_folder = [&](const std::string& folder, const std::string& below, const std::string& shown) {
        files_below(folder, below, [&](const std::string& file) {
            const bool code = ends_with_any(file, {".cs", ".cpp", ".hpp", ".h"});
            std::string text;
            if ((!code && !is_sheet(file)) || !platform::read_text(platform::join(folder, file), text)) return;
            if (code) words.add_code(text, shown + file);
            else words.add_sheet(text);
        }, !alone);
    };
    if (own.empty()) learn_folder(root, {}, {});
    else {
        learn_folder(root, own, {});
        learn_folder(root, "source", {});
        for (const assets::GamePackage& p : packages) learn_folder(p.folder, {}, p.name + "/");
    }
    for (const std::string& folder : localization_folders(root)) {
        std::string error;
        text::LocalizationSource table;
        if (table.load(platform::join(root, folder), error)) { words.tables.push_back(std::move(table)); words.project_has_tables = true; }
        else add(folder + "/source.json", {}, IssueKind::File, error);
    }
    words.class_names.assign(words.classes.begin(), words.classes.end());
    for (const text::LocalizationSource& t : words.tables) for (const text::TermDefinition& d : t.terms) words.term_names.push_back(d.key);
}

void Checker::check_declaration(const std::string& file, TextPlace name, TextPlace value, std::string_view property, std::string_view text) {
    if (parse_property_id(property) == PropertyId::Unknown) {
        const std::vector<std::string_view> known = known_properties();
        add(file, name, IssueKind::Property, "there is no property " + std::string(property) + nearest(property, known));
        return;
    }
    add(file, value, IssueKind::Value, std::string(property) + " does not take \"" + std::string(text) + "\"; it takes " + std::string(property_info(property)->syntax) + (property_info(property)->takes_inherit ? " | inherit" : ""));
}

void Checker::check_sheet(const std::string& file) {
    const std::string* text = text_of(file);
    if (text == nullptr) { add(file, {}, IssueKind::File, "cannot read the file"); return; }
    Stylesheet sheet;
    std::vector<StyleIssue> issues;
    std::vector<SheetSelector> selectors;
    (void)sheet.parse(*text, issues, file, &selectors);
    for (const StyleIssue& i : issues) {
        told.emplace(file, i.line, i.message);
        const TextPlace at{i.line, i.column};
        if (i.property.empty()) { add(file, at, i.kind, i.message); continue; }
        const std::string lead = "unknown declaration " + i.property + ": ";
        check_declaration(file, at, at, i.property, std::string_view(i.message).substr(std::min(lead.size(), i.message.size())));
    }
    std::vector<std::string_view> types;
    for (const ElementTypeInfo& t : element_types()) types.push_back(t.type);
    for (const SheetSelector& s : selectors)
        for (std::size_t p = 0; p < s.selector.parts.size(); ++p) {
            const std::string& type = s.selector.parts[p].type;
            if (!type.empty() && type != "*" && element_type_info(type) == nullptr) add(file, sheet_place(*text, s.at[p]), IssueKind::Element, "there is no element " + type + nearest(type, types));
        }
}

void Checker::check_inline(const std::string& file, std::string_view source, const MarkupAttribute& attribute) {
    const std::string_view text = attribute.value;
    const auto place = [&](std::string_view part) { return text_place(source, attribute.offset(static_cast<std::size_t>(part.data() - text.data()))); };
    for (const DeclarationText& d : declaration_texts(text)) {
        if (d.value.data() == nullptr) { add(file, place(d.property), IssueKind::Syntax, "declaration without ':' : " + std::string(d.property)); continue; }
        if (d.property.starts_with("--")) continue;
        CompiledDeclaration compiled;
        CompiledExtras extras;
        std::vector<std::string> strings;
        std::vector<std::vector<Transition>> transitions;
        std::string note;
        if (!compile_declaration(d.property, d.value, d.value.find("var(") != std::string_view::npos, compiled, strings, transitions, &note, &extras)) check_declaration(file, place(d.property), place(d.value), d.property, d.value);
        else if (!note.empty()) add(file, place(d.value), IssueKind::Value, std::move(note));
    }
}

void Checker::check_attribute(const std::string& file, std::string_view source, const MarkupTag& tag, const MarkupAttribute& attribute) {
    const std::string_view element = tag.type == "UXML" ? std::string_view("UI") : std::string_view(tag.type), name = attribute.name;
    if (name == "xmlns" || name.find(':') != std::string_view::npos || !known_element(element)) return;
    const AttributeInfo* info = attribute_info(element, name);
    if (info == nullptr) {
        if (name.starts_with("data-")) return;
        std::vector<std::string_view> known;
        std::string_view readers;
        for (const AttributeInfo& a : attributes()) {
            if (attribute_applies(a, element)) known.push_back(a.name);
            if (a.name == name) readers = a.elements;
        }
        std::string message = std::string(element) + " has no attribute " + std::string(name);
        if (readers.empty()) message += nearest(name, known);
        else { message += ", which belongs to "; for (const char c : readers) if (c == ' ') message += ", "; else message.push_back(c); }
        unknown(file, text_place(source, attribute.at), IssueKind::Attribute, std::move(message), words.named_in_code(name));
        return;
    }
    // the words between separators, each with its place
    const auto each = [&](std::string_view separators, const std::function<void(std::string_view, TextPlace)>& visit) {
        const std::string_view value = attribute.value;
        for (std::size_t at = 0; at < value.size();) {
            const std::size_t end = std::min(value.find_first_of(separators, at), value.size());
            std::size_t first = at, last = end;
            while (first < last && value[first] == ' ') ++first;
            while (last > first && value[last - 1] == ' ') --last;
            if (last > first) visit(value.substr(first, last - first), text_place(source, attribute.offset(first)));
            at = end + 1;
        }
    };
    const auto term = [&](std::string_view key, TextPlace at) {
        if (words.has_term(key)) return;
        unknown(file, at, IssueKind::Term, (words.project_has_tables ? "no localisation table holds the key " : "the project has no localisation table for the key ") + std::string(key) + nearest(key, words.term_names), words.named_in_code(key));
    };
    switch (info->kind) {
        case AttributeKind::Classes:
            each(" \t\r\n", [&](std::string_view c, TextPlace at) {
                if (!words.classes.contains(c)) unknown(file, at, IssueKind::Class, "no stylesheet defines the class " + std::string(c) + nearest(c, words.class_names), words.named_in_code(c));
            });
            break;
        case AttributeKind::Term:
            if (!attribute.value.empty()) term(attribute.value, text_place(source, attribute.value_at));
            break;
        case AttributeKind::Terms: each(",", term); break;
        case AttributeKind::Style: check_inline(file, source, attribute); break;
        case AttributeKind::Boolean:
        case AttributeKind::Number:
        case AttributeKind::Integer:
        case AttributeKind::Word: {
            std::string why;
            if (!attribute_takes(*info, attribute.value, why)) add(file, text_place(source, attribute.value_at), IssueKind::Value, std::string(name) + " does not take \"" + attribute.value + "\"; it takes " + why);
            break;
        }
        case AttributeKind::Name:      // the parser reports these with their places
        case AttributeKind::Device:
        case AttributeKind::Glyphs:
        case AttributeKind::Template:
        case AttributeKind::Text:
        case AttributeKind::OpenWord:
        case AttributeKind::Asset:
        case AttributeKind::Binding: break;
    }
}

// what only the loaded document says: values behind var(), a missing stylesheet, a list of credits that does not read
void Checker::check_document(const std::string& file, std::string_view source, const std::vector<MarkupTag>& tags) {
    Document doc;
    doc.keep_issues_to_itself();
    doc.set_size(800, 600);
    std::map<std::string, std::string, std::less<>> sheets;  // the file of each sheet by the name its Style gives
    for (const MarkupTag& t : tags) if (const MarkupAttribute* src = t.attribute("src"); src != nullptr && t.type == "Style") sheets[src->value] = named_file(file, src->value);
    if (!doc.load_markup(source, file, [&](std::string_view path, std::string& out) { return read_named(file, path, out); })) return;
    (void)doc.update();
    for (const DocumentIssue& i : doc.issues()) {
        const auto sheet = sheets.find(i.source);
        const std::string& in = sheet != sheets.end() ? sheet->second : file;
        if ((sheet == sheets.end() && i.source != file) || text_of(in) == nullptr || !told.emplace(in, i.line, i.message).second) continue;
        if (i.line > 0) {
            std::string_view line = *text_of(in);
            for (int n = 1; n < i.line; ++n) line.remove_prefix(line.find('\n') + 1);
            add(in, TextPlace{i.line, static_cast<int>(line.find_first_not_of(" \t")) + 1}, IssueKind::Value, i.message);
            continue;
        }
        TextPlace at;
        for (const MarkupTag& t : tags) {
            const MarkupAttribute* src = t.attribute("src");
            const bool names_it = src != nullptr && !src->value.empty() && i.message.ends_with(src->value);
            if (t.type != "Credits" && !(t.type == "Style" && names_it)) continue;
            at = text_place(source, src != nullptr ? src->value_at : t.at);
            if (names_it) break;
        }
        add(in, at, IssueKind::File, i.message);
    }
}

void Checker::check_markup(const std::string& file) {
    const std::string* text = text_of(file);
    if (text == nullptr) { add(file, {}, IssueKind::File, "cannot read the file"); return; }
    MarkupDocument parsed;
    std::vector<MarkupTag> tags;
    const bool opens = parse_markup(*text, parsed, file, &tags);
    std::vector<std::string_view> types;
    for (const ElementTypeInfo& t : element_types()) types.push_back(t.type);
    for (const MarkupIssue& i : parsed.issues) {
        told.emplace(file, i.line, i.message);
        if (i.kind != IssueKind::Element) add(file, {i.line, i.column}, i.kind, i.message);
    }
    std::set<std::string_view> templates;
    for (const MarkupTag& tag : tags) {
        const TextPlace at = text_place(*text, tag.at);
        if (!known_element(tag.type)) add(file, at, IssueKind::Element, "there is no element " + tag.type + nearest(tag.type, types));
        if (tag.parent >= 0) {
            const std::string& holder = tags[static_cast<std::size_t>(tag.parent)].type;
            const ElementTypeInfo* info = element_type_info(holder);
            if (holder == "Style" || (info != nullptr && info->leaf)) add(file, at, IssueKind::Element, holder + " shows no elements inside it, so this " + tag.type + " never shows");
        }
        if (tag.type == "Template") {
            const MarkupAttribute* name = tag.attribute("name");
            if (name == nullptr || name->value.empty()) add(file, at, IssueKind::Attribute, "a Template needs a name, by which an Instance copies it");
            else if (!templates.insert(name->value).second) add(file, text_place(*text, name->value_at), IssueKind::Value, "a second Template has the name " + name->value);
        }
        for (std::size_t a = 0; a < tag.attributes.size(); ++a) {
            const MarkupAttribute& attribute = tag.attributes[a];
            if (std::any_of(tag.attributes.begin(), tag.attributes.begin() + static_cast<std::ptrdiff_t>(a), [&](const MarkupAttribute& b) { return b.name == attribute.name; }))
                add(file, text_place(*text, attribute.at), IssueKind::Attribute, "the attribute " + attribute.name + " stands twice; the last one holds");
            check_attribute(file, *text, tag, attribute);
        }
    }
    if (opens) check_document(file, *text, tags);
}

// the folder of the nearest project.json at or above `folder`, else `folder`
std::string project_above(const std::string& folder) {
    for (std::string at = folder;;) {
        if (platform::exists(platform::join(at, "project.json"))) return at;
        const std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return folder;
        at = up;
    }
}

}  // namespace

std::size_t UiCheck::errors() const noexcept { return static_cast<std::size_t>(std::ranges::count(findings, false, &UiFinding::warning)); }

std::vector<CodeWord> code_words(std::string_view s) {
    std::vector<CodeWord> out;
    int line = 1;
    std::size_t i = 0;
    const auto skip_to = [&](std::size_t to) { to = std::min(to, s.size()); line += static_cast<int>(std::count(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(to), '\n')); i = to; };
    while (i < s.size()) {
        const std::string_view rest = s.substr(i);
        if (rest.starts_with("//")) { skip_to(s.find('\n', i)); continue; }
        if (rest.starts_with("/*")) { const std::size_t end = s.find("*/", i + 2); skip_to(end == std::string_view::npos ? s.size() : end + 2); continue; }
        if (rest[0] == '\'') {  // a character; the digits of a C++ number between two marks are read as one, which holds no text
            const std::size_t end = i + (rest.starts_with("'\\") ? 3 : 2);
            skip_to(end < s.size() && s[end] == '\'' ? end + 1 : i + 1);
            continue;
        }
        const std::size_t quote = std::min(rest.find_first_not_of("$@"), rest.size());
        if (quote >= rest.size() || rest[quote] != '"') { skip_to(i + 1); continue; }
        const std::string_view lead = rest.substr(0, quote);
        const bool verbatim = lead.find('@') != std::string_view::npos;
        std::size_t marks = 0, holes = static_cast<std::size_t>(std::ranges::count(lead, '$'));
        while (quote + marks < rest.size() && rest[quote + marks] == '"') ++marks;
        const bool raw = marks >= 3 && !verbatim;
        const int begins_at = line;
        std::string text;
        bool goes_on = false;  // a value stands in it, so only what is before the value is known
        std::size_t k = i + quote + (raw ? marks : 1);
        const std::string fence(raw ? marks : 1, '"');
        for (; k < s.size(); ++k) {
            if (raw ? s.compare(k, fence.size(), fence) == 0 : s[k] == '"' && !(verbatim && k + 1 < s.size() && s[k + 1] == '"')) break;
            if (!raw && !verbatim && s[k] == '\n') break;
            if (holes > 0 && s[k] == '{') {
                std::size_t open = 0;
                while (k + open < s.size() && s[k + open] == '{') ++open;
                if (raw ? open < holes : open % 2 == 0) { if (!goes_on) text.append(raw ? open : open / 2, '{'); k += open - 1; continue; }
                goes_on = true;
                int depth = 0;
                const std::size_t hole = k;
                for (; k < s.size() && s[k] != '\n'; ++k) { if (s[k] == '{') ++depth; else if (s[k] == '}' && --depth <= 0) break; }
                for (CodeWord& w : code_words(s.substr(hole, k - hole))) { w.line = line + static_cast<int>(std::count(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(hole), '\n')); out.push_back(std::move(w)); }
                continue;
            }
            if (!raw && !verbatim && s[k] == '\\') { ++k; if (!goes_on && k < s.size() && s[k] != 'n' && s[k] != 't') text.push_back(s[k]); continue; }
            if (verbatim && s[k] == '"') ++k;
            if (!goes_on && k < s.size()) text.push_back(s[k]);
        }
        const std::size_t end = std::min(k + fence.size(), s.size());
        // "slot-" + number: the text goes on with a value as well
        const bool open_end = goes_on || (text.size() > 2 && std::string_view("-_./").find(text.back()) != std::string_view::npos);
        if (!text.empty() && !(open_end && text.size() < 3)) {
            // a selector names its classes behind dots
            for (std::size_t dot = text.find('.'); dot != std::string::npos; dot = text.find('.', dot + 1)) {
                std::size_t to = dot + 1;
                while (to < text.size() && (text[to] == '-' || text[to] == '_' || (text[to] >= '0' && text[to] <= '9') || (text[to] >= 'a' && text[to] <= 'z') || (text[to] >= 'A' && text[to] <= 'Z'))) ++to;
                if (to > dot + 1) out.push_back(CodeWord{text.substr(dot + 1, to - dot - 1), begins_at, open_end && to == text.size()});
            }
            out.push_back(CodeWord{std::move(text), begins_at, open_end});
        }
        skip_to(end);
    }
    return out;
}

bool check_ui(std::string_view path, UiCheck& out, std::string& error) {
    out = UiCheck{};
    const std::string at = platform::absolute_path(path);
    const bool folder = platform::is_directory(at);
    if (!folder && !platform::exists(at)) { error = "there is no file or folder " + std::string(path); return false; }
    out.root = project_above(folder ? at : std::string(platform::parent_path(at)));
    Checker checker(out.root, out.findings);
    if (platform::exists(platform::join(out.root, "project.json"))) {
        if (platform::is_directory(platform::join(out.root, "assets"))) checker.own = "assets";
        if (!assets::read_packages(out.root, checker.packages, error)) return false;
    } else checker.alone = !folder;
    std::set<std::string> sheets, markup;
    const auto take = [&](const std::string& file) {
        if (is_sheet(file)) { sheets.insert(file); return true; }
        if (!ends_with_any(file, {".xml", ".uxml"})) return false;
        const std::string* text = checker.text_of(file);
        return text != nullptr && is_markup(file, *text) && markup.insert(file).second;
    };
    const std::string below = at.size() > out.root.size() ? at.substr(out.root.size() + (out.root.ends_with('/') ? 0 : 1)) : std::string();
    if (folder) files_below(out.root, below.empty() ? checker.own : below, [&](const std::string& file) { (void)take(file); });
    else if (!take(below)) { error = std::string(path) + " is no stylesheet (.uss) and no markup (.uxml, or .xml whose first element is a UI or a VisualElement)"; return false; }
    if (!folder && !markup.empty()) {
        MarkupDocument parsed;
        (void)parse_markup(*checker.text_of(below), parsed, below);
        for (const std::string& src : parsed.stylesheets) if (const std::string file = checker.named_file(below, src); checker.text_of(file) != nullptr) sheets.insert(file);
    }
    for (const std::string& file : sheets) if (const std::string* text = checker.text_of(file)) checker.words.add_sheet(*text);
    checker.learn();
    for (const std::string& file : sheets) checker.check_sheet(file);
    for (const std::string& file : markup) checker.check_markup(file);
    out.files = sheets.size() + markup.size();
    std::ranges::stable_sort(out.findings, {}, [](const UiFinding& f) { return std::tie(f.file, f.place.line, f.place.column); });
    return true;
}

core::json::Value ui_check_json(const UiCheck& check) {
    core::json::Array rows;
    for (const UiFinding& f : check.findings) {
        core::json::Object row;
        row.emplace_back("file", f.file);
        row.emplace_back("line", f.place.line);
        row.emplace_back("column", f.place.column);
        row.emplace_back("severity", f.warning ? "warning" : "error");
        row.emplace_back("kind", issue_kind_name(f.kind));
        row.emplace_back("message", f.message);
        rows.emplace_back(std::move(row));
    }
    core::json::Object out;
    out.emplace_back("project", check.root);
    out.emplace_back("files", static_cast<std::int64_t>(check.files));
    out.emplace_back("errors", static_cast<std::int64_t>(check.errors()));
    out.emplace_back("warnings", static_cast<std::int64_t>(check.findings.size() - check.errors()));
    out.emplace_back("findings", core::json::Value(std::move(rows)));
    return core::json::Value(std::move(out));
}

}  // namespace jage::ui
