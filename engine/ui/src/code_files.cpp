// The files a code editor reads about markup and stylesheets, made from the vocabulary (manual 13, "The words of a screen").
#include "jage/core/code_files.hpp"

#include "jage/core/docs.hpp"
#include "jage/core/json.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/vocabulary.hpp"

namespace jage::ui {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

// ---- the schema ---------------------------------------------------------

constexpr std::string_view kElements = "<xs:group ref=\"elements\" minOccurs=\"0\" maxOccurs=\"unbounded\"/>";

struct Schema {
    std::string& out;
    bool named;  // with the namespace

    void line(int depth, std::string_view text) { out.append(static_cast<std::size_t>(depth) * 2, ' ').append(text).push_back('\n'); }
    // <tag ...> with the description inside, or <tag .../> without one
    void described(int depth, const std::string& tag, std::string_view name, std::string_view description) {
        if (description.empty()) { line(depth, "<" + tag + "/>"); return; }
        line(depth, "<" + tag + "><xs:annotation><xs:documentation>" + core::xml_text(description) + "</xs:documentation></xs:annotation></" + std::string(name) + ">");
    }
    void words(int depth, const std::vector<WordValue>& list) {
        line(depth, "<xs:restriction base=\"xs:string\">");
        for (const WordValue& w : list) described(depth + 1, "xs:enumeration value=\"" + escape_markup(w.name) + "\"", "xs:enumeration", w.description);
        line(depth, "</xs:restriction>");
    }
    void word_type(const std::string& name, const std::vector<WordValue>& list) {
        line(1, "<xs:simpleType name=\"" + name + "\">");
        words(2, list);
        line(1, "</xs:simpleType>");
    }
    void pattern_type(const std::string& name, std::string_view pattern) {
        line(1, "<xs:simpleType name=\"" + name + "\"><xs:restriction base=\"xs:string\"><xs:pattern value=\"" + std::string(pattern) + "\"/></xs:restriction></xs:simpleType>");
    }
    // a word of the list, or what `other` takes
    void open_type(const std::string& name, const std::vector<WordValue>& list, const std::string& other) {
        line(1, "<xs:simpleType name=\"" + name + "\">");
        line(2, "<xs:union>");
        line(3, "<xs:simpleType>");
        words(4, list);
        line(3, "</xs:simpleType>");
        line(3, "<xs:simpleType>" + other + "</xs:simpleType>");
        line(2, "</xs:union>");
        line(1, "</xs:simpleType>");
    }

    static std::string type_of(const AttributeInfo& a) {
        switch (a.kind) {
            case AttributeKind::Boolean: return "boolean";
            case AttributeKind::Number: return "number";
            case AttributeKind::Integer: return "whole-number";
            case AttributeKind::Name: return "element-name";
            case AttributeKind::Device: return "device";
            case AttributeKind::Glyphs: return "glyphs";
            case AttributeKind::Word:
            case AttributeKind::OpenWord: return std::string(a.name);
            case AttributeKind::Text:
            case AttributeKind::Classes:
            case AttributeKind::Style:
            case AttributeKind::Asset:
            case AttributeKind::Term:
            case AttributeKind::Terms:
            case AttributeKind::Binding:
            case AttributeKind::Template: return "xs:string";
        }
        return "xs:string";
    }
    void attribute(int depth, const AttributeInfo& a, std::string_view element) {
        const bool template_name = a.kind == AttributeKind::Name && element == "Template";  // no element's: a dot is free in it
        const bool required = template_name || a.kind == AttributeKind::Template;
        described(depth, "xs:attribute name=\"" + std::string(a.name) + "\" type=\"" + (template_name ? "xs:string" : type_of(a)) + "\"" + (required ? " use=\"required\"" : ""), "xs:attribute",
                  template_name ? "The name an Instance names in its attribute template." : a.description);
    }
    static bool everywhere(const AttributeInfo& a) { return a.elements.empty() && a.kind != AttributeKind::Name; }

    void simple_types() {
        word_type("boolean", {{"true", 1, "Yes."}, {"false", 0, "No."}});
        pattern_type("number", "[+\\-]?([0-9]+\\.?[0-9]*|\\.[0-9]+)([eE][+\\-]?[0-9]+)?");
        pattern_type("whole-number", "-?[0-9]+");
        pattern_type("element-name", "[^.]*");
        bool device = false, glyphs = false;
        for (const AttributeInfo& a : attributes()) {
            const std::vector<WordValue> list = attribute_words(a);
            if (a.kind == AttributeKind::Word) word_type(std::string(a.name), list);
            if (a.kind == AttributeKind::OpenWord) open_type(std::string(a.name), list, "<xs:restriction base=\"xs:string\"/>");
            if (a.kind == AttributeKind::Device && !device) { device = true; word_type("device", list); }
            if (a.kind == AttributeKind::Glyphs && !glyphs) {
                glyphs = true;
                word_type("glyph", list);
                pattern_type("native-key", "key/native/[0-9]+");
                line(1, "<xs:simpleType name=\"one-glyph\"><xs:union memberTypes=\"glyph native-key\"/></xs:simpleType>");
                line(1, "<xs:simpleType name=\"glyphs\"><xs:union memberTypes=\"glyph\"><xs:simpleType><xs:list itemType=\"one-glyph\"/></xs:simpleType></xs:union></xs:simpleType>");
            }
        }
    }
    void element_type(const ElementTypeInfo& type) {
        line(1, "<xs:complexType name=\"" + std::string(type.type) + "\" mixed=\"true\">");
        if (!type.leaf) line(2, kElements);
        for (const AttributeInfo& a : attributes()) if (!everywhere(a) && attribute_applies(a, type.type)) attribute(2, a, type.type);
        line(2, "<xs:attributeGroup ref=\"every-element\"/>");
        line(1, "</xs:complexType>");
    }
    void page(std::string_view name, std::string_view description) {
        const std::string element(name), prefix = named ? "ui:" : "";
        line(1, "<xs:element name=\"" + element + "\" type=\"" + (element_type_info(name) != nullptr ? element : "Page") + "\">");
        line(2, "<xs:annotation><xs:documentation>" + core::xml_text(description) + "</xs:documentation></xs:annotation>");
        line(2, "<xs:key name=\"" + element + "-templates\"><xs:selector xpath=\".//" + prefix + "Template\"/><xs:field xpath=\"@name\"/></xs:key>");
        line(2, "<xs:keyref name=\"" + element + "-instances\" refer=\"" + element + "-templates\"><xs:selector xpath=\".//" + prefix + "Instance\"/><xs:field xpath=\"@template\"/></xs:keyref>");
        line(1, "</xs:element>");
    }
    void write() {
        line(0, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
        line(0, "<!-- The elements and attributes of a screen. The engine writes this file: a change here is lost. -->");
        const std::string space(kMarkupNamespace);
        line(0, "<xs:schema xmlns:xs=\"http://www.w3.org/2001/XMLSchema\"" + (named ? " xmlns=\"" + space + "\" xmlns:ui=\"" + space + "\" targetNamespace=\"" + space + "\"" : std::string()) + " elementFormDefault=\"qualified\">");
        page("UI", "A screen: its stylesheets and its elements.");
        page("UXML", "The same as UI.");
        page("VisualElement", "A part of a screen that has no page of its own around it, such as a row of the settings.");
        line(1, "<xs:complexType name=\"Page\" mixed=\"true\">");
        line(2, kElements);
        for (const AttributeInfo& a : attributes()) if (attribute_applies(a, "UI")) attribute(2, a, "UI");
        line(1, "</xs:complexType>");
        line(1, "<xs:complexType name=\"Style\">");
        for (const AttributeInfo& a : attributes()) if (attribute_applies(a, "Style")) attribute(2, a, "Style");
        line(1, "</xs:complexType>");
        line(1, "<xs:group name=\"elements\">");
        line(2, "<xs:choice>");
        described(3, "xs:element name=\"Style\" type=\"Style\"", "xs:element", "A stylesheet of the screen.");
        for (const ElementTypeInfo& t : element_types()) described(3, "xs:element name=\"" + std::string(t.type) + "\" type=\"" + std::string(t.type) + "\"", "xs:element", t.description);
        line(2, "</xs:choice>");
        line(1, "</xs:group>");
        for (const ElementTypeInfo& t : element_types()) element_type(t);
        line(1, "<xs:attributeGroup name=\"every-element\">");
        for (const AttributeInfo& a : attributes()) if (everywhere(a)) attribute(2, a, {});
        line(1, "</xs:attributeGroup>");
        simple_types();
        line(0, "</xs:schema>");
    }
};

void write_schema(std::string& out) { out.clear(); Schema{out, true}.write(); }
void write_plain_schema(std::string& out) { out.clear(); Schema{out, false}.write(); }
// markup whose first element names no namespace, which the catalog cannot lead to the schema
bool has_no_namespace(std::string_view path, std::string_view text) {
    if (text.empty()) return path.ends_with(".xml") || path.ends_with(".uxml");
    return is_markup(path, text) && first_tag(text).find("xmlns") == std::string_view::npos;
}
void write_catalog(std::string& out) {
    out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<catalog xmlns=\"urn:oasis:names:tc:entity:xmlns:xml:catalog\">\n  <uri name=\"" + std::string(kMarkupNamespace) + "\" uri=\"jage-ui.xsd\"/>\n</catalog>\n";
}

// ---- the data for stylesheets -------------------------------------------

Value entry(std::string name, std::string description) {
    Object o;
    o.emplace_back("name", std::move(name));
    if (!description.empty()) o.emplace_back("description", std::move(description));
    return Value(std::move(o));
}

void write_style_data(std::string& out) {
    Array rows, states;
    for (const PropertyInfo& p : properties()) {
        Value row = entry(std::string(p.name), std::string(p.description) + (p.inherits ? " It also holds for the elements inside." : ""));
        row.set("syntax", p.syntax);
        Array words;
        for (const WordValue& w : p.words) words.push_back(entry(std::string(w.name), std::string(w.description)));
        if (p.syntax == "<color>") {
            for (const ColorName& c : color_names()) words.push_back(entry(std::string(c.name), {}));
            words.push_back(entry("transparent", {}));
        }
        if (p.takes_inherit) words.push_back(entry("inherit", "As the element around it."));
        if (!words.empty()) row.set("values", Value(std::move(words)));
        rows.push_back(std::move(row));
    }
    for (const WordValue& w : pseudo_classes()) states.push_back(entry(":" + std::string(w.name), std::string(w.description)));
    Object data;
    data.emplace_back("version", 1.1);
    data.emplace_back("properties", Value(std::move(rows)));
    data.emplace_back("pseudoClasses", Value(std::move(states)));
    out = core::json::write(Value(std::move(data)));
}

using core::CodeFileUse;
JAGE_CODE_FILE("ui/jage-ui.xsd", CodeFileUse::Schema, &write_schema);
JAGE_CODE_FILE("ui/jage-ui-plain.xsd", CodeFileUse::PlainSchema, &write_plain_schema, &has_no_namespace);
JAGE_CODE_FILE("ui/catalog.xml", CodeFileUse::Catalog, &write_catalog);
JAGE_CODE_FILE("ui/uss.css-data.json", CodeFileUse::StyleData, &write_style_data);

// ---- the reference ------------------------------------------------------

// a text inside a cell of a table, where a bar ends the cell
std::string cell(std::string_view text) {
    std::string out;
    for (const char c : text) { if (c == '|') out.push_back('\\'); out.push_back(c); }
    return out;
}
std::string word_list(std::span<const WordValue> words) {
    std::string out;
    for (const WordValue& w : words) out += (out.empty() ? "`" : ", `") + std::string(w.name) + "`";
    return out;
}
std::string takes(const AttributeInfo& a) {
    switch (a.kind) {
        case AttributeKind::Text: return "text";
        case AttributeKind::Name: return "a name without a `.`";
        case AttributeKind::Classes: return "names of classes between spaces";
        case AttributeKind::Style: return "declarations as in a stylesheet";
        case AttributeKind::Boolean: return "`true`, `false`";
        case AttributeKind::Number: return "a number";
        case AttributeKind::Integer: return "a whole number";
        case AttributeKind::Word: return word_list(a.words);
        case AttributeKind::OpenWord: return word_list(a.words) + " or another text";
        case AttributeKind::Asset: return "a file";
        case AttributeKind::Term: return "a key of the localisation tables";
        case AttributeKind::Terms: return "keys of the localisation tables between commas";
        case AttributeKind::Binding: return "a path into the document's data";
        case AttributeKind::Device: return word_list(attribute_words(a));
        case AttributeKind::Glyphs: return "names of keys and buttons between spaces, such as `key/e` or `pad/south`";
        case AttributeKind::Template: return "the name of a Template";
    }
    return "text";
}
}  // namespace

std::string vocabulary_reference() {
    std::string out = "# UI elements, attributes and properties\n\nWhat a markup file and a stylesheet can say. The schema and the data in `cache/code/ui` that code editors read, and `jage ui check`, come from the same tables.\n\n"
          "## Elements\n\n| Element | What it is | Focusable | Holds elements | Default picking |\n|---|---|---|---|---|\n";
    for (const ElementTypeInfo& type : element_types()) out += "| " + std::string(type.type) + " | " + cell(type.description) + " | " + (type.focusable ? "yes" : "no") + " | " + (type.leaf ? "no" : "yes") + " | " + (type.default_picking ? "position" : "ignore") + " |\n";
    out += "\n## Attributes\n\nAn attribute whose name begins with `data-` is free: C# reads it with `GetAttribute`.\n\n| Attribute | Elements | Takes | What it does |\n|---|---|---|---|\n";
    for (const AttributeInfo& a : attributes()) {
        std::string elements(a.elements.empty() ? std::string_view("every") : a.elements);
        for (std::size_t at = elements.find(' '); at != std::string::npos; at = elements.find(' ', at + 2)) elements.insert(at, 1, ',');
        out += "| `" + std::string(a.name) + "` | " + elements + " | " + takes(a) + " | " + cell(a.description) + " |\n";
    }
    out += "\n## Properties\n\n| Property | Values | Inherited | What it does |\n|---|---|---|---|\n";
    for (const PropertyInfo& p : properties()) out += "| `" + std::string(p.name) + "` | `" + cell(std::string(p.syntax) + (p.takes_inherit ? " | inherit" : "")) + "` | " + (p.inherits ? "yes" : "no") + " | " + cell(p.description) + " |\n";
    out += "\n## States of a selector\n\n| State | When it holds |\n|---|---|\n";
    for (const WordValue& w : pseudo_classes()) out += "| `:" + std::string(w.name) + "` | " + cell(w.description) + " |\n";
    out += "\n## Conditions of @media\n\n| Condition | Takes | When it holds |\n|---|---|---|\n";
    for (const MediaFeatureInfo& m : media_features()) out += "| `" + std::string(m.name) + "` | " + std::string(m.values) + " | " + cell(m.description) + " |\n";
    return out;
}

}  // namespace jage::ui
