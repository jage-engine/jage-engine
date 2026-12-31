#include "jage/ui/markup.hpp"

#include <charconv>
#include <cstdint>
#include <memory>
#include <map>
#include <unordered_map>

#include "jage/platform/window.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/input_glyphs.hpp"

namespace jage::ui {
namespace {
struct Parser {
    std::string_view s;
    std::size_t i = 0;
    MarkupDocument& doc;
    std::vector<MarkupTag>* tags;
    std::map<std::string, Element*> templates;
    struct Read { std::string_view name, raw; std::size_t at, value_at; };
    std::vector<Read> read;  // the attributes of the tag read last
    int inside = -1;         // the tag whose children are read, by index in `tags`
    Parser(std::string_view src, MarkupDocument& d, std::vector<MarkupTag>* t) : s(src), doc(d), tags(t) {}

    void issue(std::string message, std::size_t at, IssueKind kind = IssueKind::Syntax) {
        const TextPlace place = text_place(s, at);
        doc.issues.push_back(MarkupIssue{place.line, std::move(message), place.column, kind});
    }
    void issue(std::string message) { issue(std::move(message), i); }
    [[nodiscard]] std::size_t value_at(std::string_view name, std::size_t otherwise) const {
        for (std::size_t k = read.size(); k-- > 0;) if (read[k].name == name) return read[k].value_at;
        return otherwise;
    }
    // the tag just read joins the list; its index, or -1 without a list
    int keep(std::string_view type, std::size_t at) {
        if (tags == nullptr) return -1;
        MarkupTag tag;
        tag.type = std::string(type);
        tag.at = at;
        tag.parent = inside;
        for (const Read& a : read) {
            MarkupAttribute& out = tag.attributes.emplace_back();
            out.name = std::string(a.name);
            out.at = a.at;
            out.value_at = a.value_at;
            out.value = a.raw.data() == nullptr ? std::string("true") : decode(a.raw, a.raw.find('&') != std::string_view::npos ? &out.origins : nullptr);
            for (std::uint32_t& o : out.origins) o += static_cast<std::uint32_t>(a.value_at);
        }
        tags->push_back(std::move(tag));
        return static_cast<int>(tags->size()) - 1;
    }
    void skip_ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; }
    static bool is_name(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' || c == '.'; }
    std::string read_name() { const std::size_t start = i; while (i < s.size() && is_name(s[i])) ++i; return std::string(s.substr(start, i - start)); }
    // "#65" and "#x41" name a character; any other text names none
    static bool character_reference(std::string_view ent, char32_t& cp) {
        if (ent.size() < 2 || ent[0] != '#') return false;
        const bool hex = ent[1] == 'x';
        const std::string_view digits = ent.substr(hex ? 2 : 1);
        std::uint32_t value = 0;
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, hex ? 16 : 10);
        if (digits.empty() || ec != std::errc() || end != digits.data() + digits.size() || value == 0 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return false;
        cp = static_cast<char32_t>(value);
        return true;
    }
    static std::string decode(std::string_view text, std::vector<std::uint32_t>* origins = nullptr) {
        std::string out;
        for (std::size_t k = 0; k < text.size();) {
            if (origins != nullptr) origins->resize(out.size() + 1, static_cast<std::uint32_t>(k));
            if (text[k] != '&') { out.push_back(text[k++]); continue; }
            const std::size_t semi = text.find(';', k);
            if (semi == std::string_view::npos) { out.push_back(text[k++]); continue; }
            const std::string_view ent = text.substr(k + 1, semi - k - 1);
            if (ent == "lt") out.push_back('<'); else if (ent == "gt") out.push_back('>'); else if (ent == "amp") out.push_back('&'); else if (ent == "quot") out.push_back('"'); else if (ent == "apos") out.push_back('\'');
            else if (char32_t cp = 0; character_reference(ent, cp)) text::utf8_append(out, cp);
            else { out.append(text.substr(k, semi - k + 1)); }
            k = semi + 1;
        }
        return out;
    }
    bool parse_attributes(Element& e, std::string& src_attr, bool& self_closing) {
        self_closing = false;
        read.clear();
        const std::size_t tag = i;
        while (true) {
            skip_ws();
            if (i >= s.size()) { issue("unterminated tag", tag); return false; }
            if (s[i] == '/' ) { ++i; if (i < s.size() && s[i] == '>') { ++i; self_closing = true; return true; } issue("'/' without '>'"); return false; }
            if (s[i] == '>') { ++i; return true; }
            const std::size_t at = i;
            const std::string key = read_name();
            if (key.empty()) { issue(std::string("unexpected character '") + s[i] + "' in tag"); return false; }
            skip_ws();
            if (i >= s.size() || s[i] != '=') { read.push_back(Read{s.substr(at, key.size()), {}, at, at}); e.set_attribute(key, "true"); continue; }
            ++i;
            skip_ws();
            if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) { issue("attribute " + key + " without a quoted value", at); return false; }
            const char quote = s[i++];
            const std::size_t start = i;
            while (i < s.size() && s[i] != quote) ++i;
            if (i >= s.size()) { issue("unterminated attribute value", start - 1); return false; }
            const std::string_view raw = s.substr(start, i - start);
            const std::string value = decode(raw);
            read.push_back(Read{s.substr(at, key.size()), raw, at, start});
            ++i;
            if (key == "src") src_attr = value;
            e.set_attribute(key, value);
        }
    }
    void append_text(Element& parent, std::string_view raw) {
        std::string text = decode(raw);
        // collapse whitespace runs; trim the ends
        std::string collapsed;
        bool space = false;
        for (const char c : text) { if (c == ' ' || c == '\n' || c == '\t' || c == '\r') { space = true; continue; } if (space && !collapsed.empty()) collapsed.push_back(' '); space = false; collapsed.push_back(c); }
        if (collapsed.empty()) return;
        if (parent.text().empty()) parent.set_text(collapsed); else parent.set_text(parent.text() + " " + collapsed);
    }
    // the tags read while it lives stand in the tag `at`
    struct Inside {
        Parser& parser;
        int outer;
        Inside(Parser& p, int at) : parser(p), outer(p.inside) { if (at >= 0) p.inside = at; }
        ~Inside() { parser.inside = outer; }
        Inside(const Inside&) = delete;
        Inside& operator=(const Inside&) = delete;
    };
    bool parse_children(Element& parent, std::string_view closing_name) {
        while (i < s.size()) {
            const std::size_t lt = s.find('<', i);
            if (lt == std::string_view::npos) { append_text(parent, s.substr(i)); i = s.size(); break; }
            if (lt > i) append_text(parent, s.substr(i, lt - i));
            i = lt + 1;
            if (s.compare(i, 3, "!--") == 0) { const std::size_t end = s.find("-->", i); if (end == std::string_view::npos) { issue("unterminated comment", lt); return false; } i = end + 3; continue; }
            if (i < s.size() && s[i] == '?') { const std::size_t end = s.find("?>", i); if (end == std::string_view::npos) { issue("unterminated processing instruction", lt); return false; } i = end + 2; continue; }
            if (i < s.size() && s[i] == '/') {
                ++i;
                const std::string name = read_name();
                skip_ws();
                if (i < s.size() && s[i] == '>') ++i;
                if (name != closing_name) { issue("closing tag </" + name + "> does not match <" + std::string(closing_name) + ">", lt); return false; }
                return true;
            }
            const std::string type = read_name();
            if (type.empty()) { issue("tag without a name", lt); return false; }
            const std::string short_type = type.find(':') != std::string::npos ? type.substr(type.rfind(':') + 1) : type;
            if (short_type == "UI" || short_type == "UXML") {
                // the document wrapper: its children are top-level elements
                Element tmp("UI");
                std::string src;
                bool self;
                if (!parse_attributes(tmp, src, self)) return false;
                const Inside children(*this, keep(short_type, lt + 1));
                if (&parent == doc.root.get() && !tmp.attribute("default-focus").empty())
                    parent.set_attribute("default-focus", tmp.attribute("default-focus"));
                if (!self && !parse_children(parent, type)) return false;
                continue;
            }
            if (short_type == "Style") {
                Element tmp("Style");
                std::string src;
                bool self;
                if (!parse_attributes(tmp, src, self)) return false;
                const Inside children(*this, keep(short_type, lt + 1));
                if (!src.empty()) doc.stylesheets.push_back(src);
                if (!self && !parse_children(tmp, type)) return false;
                continue;
            }
            if (element_type_info(short_type) == nullptr) issue("unknown element type " + short_type + " (kept as VisualElement)", lt + 1, IssueKind::Element);
            ElementPtr e = make_element(element_type_info(short_type) != nullptr ? short_type : "VisualElement");
            std::string src;
            bool self = false;
            if (!parse_attributes(*e, src, self)) return false;
            const Inside children(*this, keep(short_type, lt + 1));
            if (short_type != "Template" && e->name().find('.') != std::string_view::npos)
                issue("the name \"" + std::string(e->name()) + "\" is found by no Find, Query or style sheet, which read a class after its '.': use '-' or '_'", value_at("name", lt + 1), IssueKind::Value);
            if (short_type == "InputGlyph" || short_type == "InputPrompt") {
                if (const auto it = e->attributes().find("device-class"); it != e->attributes().end() && !it->second.empty() && it->second != "active") {
                    platform::DeviceClass cls = platform::DeviceClass::None;
                    if (!platform::device_class_named(it->second, cls)) issue("unknown device-class value '" + it->second + "'", value_at("device-class", lt + 1), IssueKind::Value);
                }
                for (const char* attr : {"glyph", "glyph-keyboard", "glyph-gamepad", "glyph-touch"}) {
                    const auto it = e->attributes().find(attr);
                    if (it == e->attributes().end() || it->second.empty()) continue;
                    const std::string_view v = it->second;
                    std::size_t pos = 0;
                    while (pos < v.size()) {
                        while (pos < v.size() && (v[pos] == ' ' || v[pos] == '\t')) ++pos;
                        if (pos >= v.size()) break;
                        std::size_t end = pos;
                        while (end < v.size() && v[end] != ' ' && v[end] != '\t') ++end;
                        const std::string_view tok = v.substr(pos, end - pos);
                        if (glyph_named(tok) == GlyphId::None) issue("unknown glyph '" + std::string(tok) + "'", value_at(attr, lt + 1) + static_cast<std::size_t>(tok.data() - v.data()), IssueKind::Value);
                        pos = end;
                    }
                }
            }
            if (short_type == "Template") {
                const std::string tname = e->attribute("name");
                if (!self && !parse_children(*e, type)) return false;
                Element& stored = parent.add(std::move(e));
                stored.style().display = Display::None;
                stored.set_inline_property("display", "none");
                if (!tname.empty()) templates[tname] = &stored;
                continue;
            }
            if (short_type == "Instance") {
                const std::string tname = e->attribute("template");
                const auto it = templates.find(tname);
                if (it == templates.end()) issue("instance of unknown template " + tname, value_at("template", lt + 1), IssueKind::Value);
                else {
                    std::unordered_map<const Element*, Element*> copies;
                    for (const ElementPtr& c : it->second->children()) e->add(c->clone(copies));
                }
                if (!self && !parse_children(*e, type)) return false;
                parent.add(std::move(e));
                continue;
            }
            Element& stored = parent.add(std::move(e));
            if (!self && !parse_children(stored, type)) return false;
        }
        if (!closing_name.empty()) { issue("missing closing tag </" + std::string(closing_name) + ">"); return false; }
        return true;
    }
};
}  // namespace

bool parse_markup(std::string_view source, MarkupDocument& out, std::string_view name, std::vector<MarkupTag>* tags) {
    out.root = make_element("VisualElement");
    out.root->set_name(name.empty() ? "document" : std::string(name));
    out.stylesheets.clear();
    out.issues.clear();
    if (tags != nullptr) tags->clear();
    Parser p(source, out, tags);
    const bool ok = p.parse_children(*out.root, "");
    for (const MarkupIssue& i : out.issues) if (i.message.starts_with("missing") || i.message.starts_with("unterminated") || i.message.starts_with("closing")) return false;
    return ok;
}

std::string escape_markup(std::string_view text) {
    std::string out;
    for (const char c : text) { if (c == '<') out += "&lt;"; else if (c == '>') out += "&gt;"; else if (c == '&') out += "&amp;"; else if (c == '"') out += "&quot;"; else out.push_back(c); }
    return out;
}

namespace {
void write(const Element& e, std::string& out, int depth) {
    const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    out += indent + "<" + std::string(e.type());
    const bool secret = e.password_protected();  // a password field's text, and its wrapper's, are never written, typed or authored
    for (const auto& [k, v] : e.attributes()) { if ((k == "text" && v == e.text()) || (secret && (k == "text" || k == "label"))) continue; out += " " + k + "=\"" + escape_markup(v) + "\""; }
    const bool made = e.type() == "Instance" || e.type() == "Credits";  // its children come from the template, or from the credits file
    if ((e.children().empty() || made) && (e.text().empty() || secret)) { out += "/>\n"; return; }
    out += ">";
    if (!e.text().empty() && !secret) out += escape_markup(e.text());
    if (e.children().empty()) { out += "</" + std::string(e.type()) + ">\n"; return; }
    out += "\n";
    if (!made) for (const ElementPtr& c : e.children()) write(*c, out, depth + 1);
    out += indent + "</" + std::string(e.type()) + ">\n";
}
}  // namespace

std::string serialize_markup(const Element& root, const std::vector<std::string>& stylesheets) {
    const auto focus = root.attribute("default-focus");
    std::string out = focus.empty() ? "<UI>\n" : "<UI default-focus=\"" + escape_markup(focus) + "\">\n";
    for (const std::string& s : stylesheets) out += "  <Style src=\"" + escape_markup(s) + "\"/>\n";
    for (const ElementPtr& c : root.children()) write(*c, out, 1);
    out += "</UI>\n";
    return out;
}

}  // namespace jage::ui
