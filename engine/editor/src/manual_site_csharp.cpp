// The portal's C# API page, read from the compiler's XML documentation of the runtime assemblies (manual 14, "The documentation portal").
#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "manual_site.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor::manual_site {
namespace {

struct Member {
    char kind = 'M';
    std::string shown, html, md;
};

struct Type {
    std::string full, shown, space, assembly, summary, summary_md;
    std::vector<Member> members;
};

void escape_to(std::string& out, std::string_view s) {
    for (const char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out += c; break;
        }
    }
}

// XML text without its five named entities
std::string decoded(std::string_view s) {
    constexpr std::pair<std::string_view, char> kEntities[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        bool hit = false;
        if (s[i] == '&')
            for (const auto& [name, c] : kEntities)
                if (s.substr(i).starts_with(name)) {
                    out += c;
                    i += name.size() - 1;
                    hit = true;
                    break;
                }
        if (!hit) out += s[i];
    }
    return out;
}

std::string attribute(std::string_view tag, std::string_view name) {
    const std::string key = " " + std::string(name) + "=\"";
    const std::size_t at = tag.find(key);
    if (at == std::string_view::npos) return {};
    const std::size_t end = tag.find('"', at + key.size());
    return end == std::string_view::npos ? std::string() : decoded(tag.substr(at + key.size(), end - at - key.size()));
}

// a documentation id's dotted name with C# keywords for the System types and without namespaces
std::string shown_type(std::string_view s) {
    static const std::map<std::string_view, std::string_view> kKeywords = {
        {"System.Boolean", "bool"},  {"System.Byte", "byte"},     {"System.SByte", "sbyte"},   {"System.Char", "char"},     {"System.Decimal", "decimal"}, {"System.Double", "double"},
        {"System.Single", "float"},  {"System.Int16", "short"},   {"System.Int32", "int"},     {"System.Int64", "long"},    {"System.UInt16", "ushort"},   {"System.UInt32", "uint"},
        {"System.UInt64", "ulong"},  {"System.Object", "object"}, {"System.String", "string"}, {"System.Void", "void"},     {"System.IntPtr", "nint"},     {"System.UIntPtr", "nuint"}};
    std::string out, word;
    const auto flush = [&] {
        if (word.empty()) return;
        if (const auto it = kKeywords.find(word); it != kKeywords.end()) out += it->second;
        else out += word.substr(word.rfind('.') == std::string::npos ? 0 : word.rfind('.') + 1);
        word.clear();
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.') {
            word += c;
            continue;
        }
        flush();
        if (c == '`') {
            std::size_t j = i + 1;
            const bool method = j < s.size() && s[j] == '`';
            if (method) ++j;
            std::size_t k = j;
            while (k < s.size() && std::isdigit(static_cast<unsigned char>(s[k])) != 0) ++k;
            // an argument position names a type parameter, an arity after a name is left out
            const bool argument = i == 0 || std::string_view("({,").find(s[i - 1]) != std::string_view::npos;
            if (argument) out += method ? "TM" + std::string(s.substr(j, k - j)) : "T" + std::string(s.substr(j, k - j));
            i = k - 1;
        } else if (c == '{') {
            out += '<';
        } else if (c == '}') {
            out += '>';
        } else if (c == ',') {
            out += ", ";
        } else if (c == '@') {
            out.insert(out.rfind(' ') == std::string::npos ? 0 : out.rfind(' ') + 1, "ref ");
        } else {
            out += c;
        }
    }
    flush();
    return out;
}

// the inline markup of a summary as HTML: cref and langword as code, every other tag left out
std::string doc_html(std::string_view xml) {
    std::string out, text;
    const auto flush = [&] {
        for (const char c : decoded(text)) {
            if (c != ' ' && c != '\n' && c != '\r' && c != '\t') escape_to(out, std::string_view(&c, 1));
            else if (!out.empty() && out.back() != ' ') out += ' ';
        }
        text.clear();
    };
    const auto code = [&](std::string_view s) {
        out += "<code>";
        escape_to(out, s);
        out += "</code>";
    };
    for (std::size_t i = 0; i < xml.size(); ++i) {
        if (xml[i] != '<') {
            text += xml[i];
            continue;
        }
        const std::size_t end = xml.find('>', i);
        if (end == std::string_view::npos) break;
        const std::string_view tag = xml.substr(i + 1, end - i - 1);
        flush();
        if (tag.starts_with("see ") || tag.starts_with("seealso ")) {
            std::string cref = attribute(tag, "cref");
            if (!cref.empty()) {
                if (cref.size() > 2 && cref[1] == ':') cref.erase(0, 2);
                const std::string path = cref.substr(0, cref.find('('));
                code(shown_type(path));
            } else if (const std::string word = attribute(tag, "langword"); !word.empty()) {
                code(word);
            }
        } else if (tag.starts_with("paramref ") || tag.starts_with("typeparamref ")) {
            code(attribute(tag, "name"));
        } else if (tag == "c" || tag == "code") {
            out += "<code>";
        } else if (tag == "/c" || tag == "/code") {
            out += "</code>";
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
        i = end;
    }
    flush();
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// the text inside the first <name>...</name> of a member, or nothing
std::string_view element(std::string_view body, std::string_view name, std::size_t& from, std::string& attributes) {
    const std::string open = "<" + std::string(name), close = "</" + std::string(name) + ">";
    for (std::size_t at = body.find(open, from); at != std::string_view::npos; at = body.find(open, at + 1)) {
        const char next = at + open.size() < body.size() ? body[at + open.size()] : '\0';
        if (next != '>' && next != ' ' && next != '/') continue;
        const std::size_t tag_end = body.find('>', at);
        if (tag_end == std::string_view::npos) return {};
        attributes = std::string(body.substr(at + 1, tag_end - at - 1));
        if (body[tag_end - 1] == '/') {
            from = tag_end + 1;
            return body.substr(tag_end, 0);
        }
        const std::size_t end = body.find(close, tag_end);
        if (end == std::string_view::npos) return {};
        from = end + close.size();
        return body.substr(tag_end + 1, end - tag_end - 1);
    }
    from = std::string_view::npos;
    return {};
}

std::string member_html(std::string_view body) {
    std::size_t at = 0;
    std::string attrs, html = doc_html(element(body, "summary", at, attrs));
    at = 0;
    if (const std::string_view value = element(body, "value", at, attrs); at != std::string_view::npos && !value.empty()) html += (html.empty() ? "" : " ") + doc_html(value);
    at = 0;
    if (const std::string_view remarks = element(body, "remarks", at, attrs); at != std::string_view::npos && !remarks.empty()) html += (html.empty() ? "" : " ") + doc_html(remarks);
    std::string params;
    for (at = 0;;) {
        const std::string_view p = element(body, "param", at, attrs);
        if (at == std::string_view::npos) break;
        params += "<li><code>";
        escape_to(params, attribute(attrs, "name"));
        params += "</code> " + doc_html(p) + "</li>";
    }
    if (!params.empty()) html += "<ul class=\"api-params\">" + params + "</ul>";
    at = 0;
    if (const std::string_view r = element(body, "returns", at, attrs); at != std::string_view::npos && !r.empty()) html += "<p class=\"api-returns\">Returns " + doc_html(r) + "</p>";
    return html;
}

std::string doc_markdown(std::string_view xml) {
    std::string out, text;
    const auto flush = [&] {
        for (const char c : decoded(text)) {
            if (c != ' ' && c != '\n' && c != '\r' && c != '\t') out += c;
            else if (!out.empty() && out.back() != ' ') out += ' ';
        }
        text.clear();
    };
    const auto code = [&](std::string_view s) {
        out += '`';
        out.append(s);
        out += '`';
    };
    for (std::size_t i = 0; i < xml.size(); ++i) {
        if (xml[i] != '<') {
            text += xml[i];
            continue;
        }
        const std::size_t end = xml.find('>', i);
        if (end == std::string_view::npos) break;
        const std::string_view tag = xml.substr(i + 1, end - i - 1);
        flush();
        if (tag.starts_with("see ") || tag.starts_with("seealso ")) {
            std::string cref = attribute(tag, "cref");
            if (!cref.empty()) {
                if (cref.size() > 2 && cref[1] == ':') cref.erase(0, 2);
                code(shown_type(cref.substr(0, cref.find('('))));
            } else if (const std::string word = attribute(tag, "langword"); !word.empty()) {
                code(word);
            }
        } else if (tag.starts_with("paramref ") || tag.starts_with("typeparamref ")) {
            code(attribute(tag, "name"));
        } else if (tag == "c" || tag == "code" || tag == "/c" || tag == "/code") {
            out += '`';
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
        i = end;
    }
    flush();
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string member_markdown(std::string_view body) {
    std::size_t at = 0;
    std::string attrs, md = doc_markdown(element(body, "summary", at, attrs));
    at = 0;
    if (const std::string_view value = element(body, "value", at, attrs); at != std::string_view::npos && !value.empty()) md += (md.empty() ? "" : " ") + doc_markdown(value);
    at = 0;
    if (const std::string_view remarks = element(body, "remarks", at, attrs); at != std::string_view::npos && !remarks.empty()) md += (md.empty() ? "" : " ") + doc_markdown(remarks);
    std::string params;
    for (at = 0;;) {
        const std::string_view p = element(body, "param", at, attrs);
        if (at == std::string_view::npos) break;
        if (!params.empty()) params += "; ";
        params += "`" + attribute(attrs, "name") + "` " + doc_markdown(p);
    }
    if (!params.empty()) md += (md.empty() ? "" : " ") + std::string("Parameters: ") + params + ".";
    at = 0;
    if (const std::string_view r = element(body, "returns", at, attrs); at != std::string_view::npos && !r.empty()) md += (md.empty() ? "" : " ") + std::string("Returns ") + doc_markdown(r);
    return md;
}

std::string slug(std::string_view prefix, std::string_view s) {
    std::string out(prefix);
    for (const char c : s) out += std::isalnum(static_cast<unsigned char>(c)) != 0 ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '-';
    return out;
}

std::string_view kind_title(char kind) {
    switch (kind) {
        case 'P': return "property";
        case 'F': return "field";
        case 'E': return "event";
        case 'C': return "constructor";
        default: return "method";
    }
}

}  // namespace

bool csharp_api_body(const std::vector<std::string>& xml_files, core::MarkdownBody& body, std::string& error, std::string* markdown) {
    std::map<std::string, Type> types;
    std::vector<std::string> assemblies;
    for (const std::string& file : xml_files) {
        std::string xml;
        if (!platform::read_text(file, xml)) {
            error = file + ": cannot read it";
            return false;
        }
        std::size_t at = 0, inner = 0;
        std::string attrs;
        const std::string_view all = xml;
        const std::string_view assembly_block = element(all, "assembly", at, attrs);
        const std::string assembly(element(assembly_block, "name", inner, attrs));
        if (assembly.empty() || all.find("<members>") == std::string_view::npos) {
            error = file + ": not the XML documentation of an assembly (no <assembly><name> and <members>)";
            return false;
        }
        assemblies.push_back(assembly);
        for (at = 0;;) {
            const std::string_view member = element(all, "member", at, attrs);
            if (at == std::string_view::npos) break;
            const std::string name = attribute(attrs, "name");
            if (name.size() < 3 || name[1] != ':') continue;
            const char kind = name[0];
            const std::string id = name.substr(2), path = id.substr(0, id.find('('));
            if (kind == 'T') {
                Type& t = types[id];
                t.full = id;
                t.assembly = assembly;
                t.summary = member_html(member);
                t.summary_md = member_markdown(member);
                continue;
            }
            const std::size_t dot = path.rfind('.');
            if (dot == std::string::npos || std::string_view("MPFE").find(kind) == std::string_view::npos) continue;
            Type& t = types[path.substr(0, dot)];
            if (t.full.empty()) {
                t.full = path.substr(0, dot);
                t.assembly = assembly;
            }
            Member m;
            const std::string leaf = path.substr(dot + 1);
            m.kind = leaf == "#ctor" ? 'C' : kind;
            m.shown = m.kind == 'C' ? shown_type(t.full) : shown_type(leaf);
            if (const std::size_t open = id.find('('); open != std::string::npos) m.shown += "(" + shown_type(std::string_view(id).substr(open + 1, id.size() - open - 2)) + ")";
            else if (kind == 'M') m.shown += "()";
            m.html = member_html(member);
            m.md = member_markdown(member);
            t.members.push_back(std::move(m));
        }
    }
    if (types.empty()) {
        error = "the XML documentation names no type";
        return false;
    }
    // a type whose prefix is a documented type is nested in it
    for (auto& [full, t] : types) {
        std::string outer = full;
        t.shown = shown_type(full.substr(full.rfind('.') + 1));
        for (std::size_t dot = outer.rfind('.'); dot != std::string::npos; dot = outer.rfind('.')) {
            outer.resize(dot);
            if (types.count(outer) == 0) break;
            t.shown = shown_type(outer.substr(outer.rfind('.') + 1)) + "." + t.shown;
        }
        t.space = outer == full || types.count(outer) != 0 ? std::string() : outer;
    }
    std::map<std::string, std::vector<const Type*>> spaces;
    for (const auto& [full, t] : types) spaces[t.space].push_back(&t);
    body = {};
    body.headings.push_back(core::MarkdownHeading{1, "c-api", "C# API"});
    std::string& html = body.html;
    html = "<h1 id=\"c-api\">C# API</h1>\n<p class=\"lead\">The types and members of ";
    for (std::size_t i = 0; i < assemblies.size(); ++i) {
        if (i > 0) html += i + 1 == assemblies.size() ? " and " : ", ";
        html += "<code>";
        escape_to(html, assemblies[i]);
        html += "</code>";
    }
    html += " a game's scripts call, with the summaries the IDE shows on hover, by namespace.</p>\n";
    std::set<std::string> ids{"c-api"};
    const auto unique = [&ids](std::string id) {
        const std::string base = id;
        for (int n = 2; !ids.insert(id).second; ++n) id = base + "-" + std::to_string(n);
        return id;
    };
    for (const auto& [space, list] : spaces) {
        const std::string title = space.empty() ? std::string("Global") : space, sid = unique(slug("ns-", title));
        body.headings.push_back(core::MarkdownHeading{2, sid, title});
        html += "<h2 id=\"" + sid + "\">";
        escape_to(html, title);
        html += "</h2>\n";
        for (const Type* t : list) {
            const std::string tid = unique(slug("t-", t->full));
            body.headings.push_back(core::MarkdownHeading{3, tid, t->shown});
            html += "<h3 id=\"" + tid + "\">";
            escape_to(html, t->shown);
            html += "</h3>\n<p class=\"api-path\"><code>";
            escape_to(html, t->full);
            html += "</code> in ";
            escape_to(html, t->assembly);
            html += "</p>\n";
            if (!t->summary.empty()) html += "<p>" + t->summary + "</p>\n";
            if (t->members.empty()) continue;
            html += "<dl class=\"api-members\">\n";
            for (const Member& m : t->members) {
                html += "<dt><code>";
                escape_to(html, m.shown);
                html += "</code><span class=\"api-kind\">" + std::string(kind_title(m.kind)) + "</span></dt>\n<dd>" + m.html + "</dd>\n";
            }
            html += "</dl>\n";
        }
    }
    if (markdown != nullptr) {
        std::string& md = *markdown;
        md = "# C# API\n\nThe types and members of ";
        for (std::size_t i = 0; i < assemblies.size(); ++i) {
            if (i > 0) md += i + 1 == assemblies.size() ? " and " : ", ";
            md += "`" + assemblies[i] + "`";
        }
        md += " a game's scripts call, with the summaries the IDE shows on hover, by namespace.\n";
        for (const auto& [space, list] : spaces) {
            const std::string title = space.empty() ? std::string("Global") : space;
            md += "\n## " + title + "\n";
            for (const Type* t : list) {
                // a generic type's name holds a backtick
                const char* const fence = t->full.find('`') == std::string::npos ? "`" : "``";
                md += "\n### " + t->shown + "\n\n" + fence + t->full + fence + " in " + t->assembly + "\n";
                if (!t->summary_md.empty()) md += "\n" + t->summary_md + "\n";
                if (t->members.empty()) continue;
                md += "\n";
                for (const Member& m : t->members) {
                    md += "- `" + m.shown + "` (" + std::string(kind_title(m.kind)) + ")";
                    if (!m.md.empty()) md += ": " + m.md;
                    md += "\n";
                }
            }
        }
    }
    return true;
}

}  // namespace jage::editor::manual_site
