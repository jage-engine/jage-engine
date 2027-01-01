// The manual's Markdown subset as static HTML (manual 02, "Manual pages").
#include "jage/core/markdown.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "jage/core/version.hpp"

namespace jage::core {
namespace {

struct Line {
    std::string_view text;
    std::size_t number = 0;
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

bool blank(std::string_view s) { return s.find_first_not_of(" \t") == std::string_view::npos; }

std::size_t indent_of(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) {
        if (c == ' ') ++n;
        else if (c == '\t') n += 4 - n % 4;
        else break;
    }
    return n;
}

// the line without its first `n` columns of indentation
std::string_view drop_indent(std::string_view s, std::size_t n) {
    std::size_t col = 0, i = 0;
    while (i < s.size() && col < n && (s[i] == ' ' || s[i] == '\t')) {
        col = s[i] == ' ' ? col + 1 : col + 4 - col % 4;
        ++i;
    }
    return s.substr(i);
}

std::string_view trim(std::string_view s) {
    const std::size_t a = s.find_first_not_of(" \t");
    if (a == std::string_view::npos) return {};
    const std::size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

std::size_t run_of(std::string_view s, std::size_t at, char c) {
    std::size_t n = 0;
    while (at + n < s.size() && s[at + n] == c) ++n;
    return n;
}

bool ascii_punct(char c) { return std::ispunct(static_cast<unsigned char>(c)) != 0; }

// a fence's backtick count and info word; 0 when the line opens none
std::size_t fence_open(std::string_view s, std::string_view& info) {
    const std::size_t n = run_of(s, 0, '`');
    if (n < 3) return 0;
    info = trim(s.substr(n));
    if (info.find('`') != std::string_view::npos) return 0;
    return n;
}

bool fence_close(std::string_view s, std::size_t n) {
    const std::size_t m = run_of(s, 0, '`');
    return m >= n && blank(s.substr(m));
}

bool thematic_break(std::string_view s) {
    if (s.empty() || (s[0] != '-' && s[0] != '*' && s[0] != '_')) return false;
    std::size_t marks = 0;
    for (const char c : s) {
        if (c == s[0]) ++marks;
        else if (c != ' ' && c != '\t') return false;
    }
    return marks >= 3;
}

// an ATX heading's level, 0 for none
int heading_level(std::string_view s) {
    const std::size_t n = run_of(s, 0, '#');
    if (n == 0 || n > 6) return 0;
    return n == s.size() || s[n] == ' ' || s[n] == '\t' ? static_cast<int>(n) : 0;
}

struct Marker {
    bool ordered = false;
    char delimiter = 0;  // '-', '*', '+', or '.' and ')' of an ordered list
    long start = 1;
    std::size_t indent = 0;   // the marker's column
    std::size_t content = 0;  // the column of the item's text
    std::size_t offset = 0;   // the byte where the item's text starts
};

bool list_marker(std::string_view line, Marker& m) {
    const std::size_t ind = indent_of(line);
    const std::string_view s = drop_indent(line, ind);
    if (s.empty()) return false;
    std::size_t width = 0;
    if (s[0] == '-' || s[0] == '*' || s[0] == '+') {
        m.ordered = false;
        m.delimiter = s[0];
        width = 1;
    } else {
        std::size_t d = 0;
        while (d < s.size() && d < 9 && std::isdigit(static_cast<unsigned char>(s[d])) != 0) ++d;
        if (d == 0 || d >= s.size() || (s[d] != '.' && s[d] != ')')) return false;
        m.ordered = true;
        m.delimiter = s[d];
        m.start = std::strtol(std::string(s.substr(0, d)).c_str(), nullptr, 10);
        width = d + 1;
    }
    if (width < s.size() && s[width] != ' ' && s[width] != '\t') return false;
    if (width == s.size()) return false;
    const std::size_t spaces = std::min<std::size_t>(indent_of(s.substr(width)), 4);
    m.indent = ind;
    m.content = ind + width + (spaces == 0 ? 1 : spaces);
    std::size_t at = line.size() - s.size() + width, col = ind + width;
    while (at < line.size() && col < m.content && (line[at] == ' ' || line[at] == '\t')) {
        col = line[at] == ' ' ? col + 1 : col + 4 - col % 4;
        ++at;
    }
    m.offset = at;
    return true;
}

bool same_list(const Marker& a, const Marker& b) { return a.ordered == b.ordered && a.delimiter == b.delimiter; }

std::string slug_of(std::string_view text) {
    std::string out;
    for (const char c : text) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0) out += static_cast<char>(std::tolower(u));
        else if (c == ' ' || c == '-') out += '-';
        else if (c == '_' || u >= 0x80) out += c;
    }
    return out;
}

constexpr int kMaxNesting = 32;

bool is_alnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }

// `[label]: target` on its own line, optionally with a quoted title
bool reference_definition(std::string_view s) {
    if (s.empty() || s[0] != '[') return false;
    const std::size_t close = s.find("]:");
    if (close == std::string_view::npos || close < 2 || s.substr(1, close - 1).find_first_of("[]") != std::string_view::npos) return false;
    std::string_view rest = trim(s.substr(close + 2));
    if (rest.empty()) return true;
    const std::size_t end = rest.find_first_of(" \t");
    if (end == std::string_view::npos) return true;
    rest = trim(rest.substr(end));
    const char q = rest.front();
    return rest.size() >= 2 && ((q == '"' && rest.back() == '"') || (q == '\'' && rest.back() == '\'') || (q == '(' && rest.back() == ')'));
}

// HTML a writer may mean as markup; a bare placeholder such as <name> or <a> stays text
std::string_view raw_html(std::string_view s) {
    if (s.starts_with("<!--")) return "an HTML comment";
    std::size_t k = 1;
    const bool closing = k < s.size() && s[k] == '/';
    if (closing) ++k;
    const std::size_t name_start = k;
    while (k < s.size() && is_alnum(s[k])) ++k;
    if (k == name_start || std::isalpha(static_cast<unsigned char>(s[name_start])) == 0 || k >= s.size()) return {};
    std::string name(s.substr(name_start, k - name_start));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const char after = s[k];
    if (after != '>' && after != ' ' && after != '/') return {};
    if (closing && after == '>') return "raw HTML: the manual writes Markdown";
    const std::size_t gt = s.find('>', k), eq = s.find('=', k);
    if (after == ' ' && gt != std::string_view::npos && eq < gt) return "raw HTML: the manual writes Markdown";
    for (const std::string_view tag : {"br", "hr", "p", "div", "span", "img", "sup", "sub", "kbd", "details", "summary", "table", "tr", "td", "th", "ul", "ol", "li", "pre", "script", "style", "iframe"})
        if (name == tag) return "raw HTML: the manual writes Markdown";
    return {};
}

class Converter {
public:
    MarkdownError error;
    const MarkdownPageOf* page_of = nullptr;
    std::vector<MarkdownLink>* links = nullptr;
    std::vector<MarkdownHeading>* headings = nullptr;
    const MarkdownPictureOf* picture_of = nullptr;
    std::vector<MarkdownImage>* images = nullptr;

    bool blocks(const std::vector<Line>& lines, bool tight, std::string& out) {
        if (depth_ > kMaxNesting) return fail(lines.empty() ? 0 : lines.front().number, "nesting deeper than " + std::to_string(kMaxNesting) + " levels of quotes and lists");
        ++depth_;
        const bool ok = blocks_at(lines, tight, out);
        --depth_;
        return ok;
    }

private:
    std::map<std::string, int> slugs_;
    std::set<std::string> ids_;
    int depth_ = 0, inline_depth_ = 0;

    bool blocks_at(const std::vector<Line>& lines, bool tight, std::string& out) {
        std::size_t i = 0;
        while (i < lines.size()) {
            const std::string_view t = lines[i].text;
            if (blank(t)) { ++i; continue; }
            const std::size_t ind = indent_of(t);
            const std::string_view s = drop_indent(t, ind);
            std::string_view info;
            if (const std::size_t n = fence_open(s, info); n > 0) {
                if (!fence(lines, i, ind, n, info, out)) return false;
                continue;
            }
            if (ind >= 4) return fail(lines[i].number, "an indented code block: the manual fences its code with ```");
            if (const int level = heading_level(s); level > 0) {
                if (!heading(lines[i], s, level, out)) return false;
                ++i;
                continue;
            }
            if (thematic_break(s)) return fail(lines[i].number, "a horizontal rule");
            if (s[0] == '>') {
                if (!quote(lines, i, out)) return false;
                continue;
            }
            if (s[0] == '|') {
                if (!table(lines, i, out)) return false;
                continue;
            }
            Marker m;
            if (list_marker(t, m)) {
                if (!list(lines, i, out)) return false;
                continue;
            }
            if (reference_definition(s)) return fail(lines[i].number, "a link reference definition: the manual writes [text](target)");
            if (!paragraph(lines, i, tight, out)) return false;
        }
        return true;
    }

    bool fail(std::size_t line, std::string what) {
        error.line = line;
        error.what = std::move(what);
        return false;
    }

    bool fence(const std::vector<Line>& lines, std::size_t& i, std::size_t ind, std::size_t n, std::string_view info, std::string& out) {
        std::size_t j = i + 1;
        while (j < lines.size() && !(indent_of(lines[j].text) < ind + 4 && fence_close(drop_indent(lines[j].text, indent_of(lines[j].text)), n))) ++j;
        if (j >= lines.size()) return fail(lines[i].number, "a fenced code block without its closing fence");
        out += "<pre><code";
        if (!info.empty()) {
            out += " class=\"language-";
            escape_to(out, info.substr(0, info.find_first_of(" \t")));
            out += '"';
        }
        out += '>';
        for (std::size_t k = i + 1; k < j; ++k) {
            escape_to(out, drop_indent(lines[k].text, ind));
            out += '\n';
        }
        out += "</code></pre>\n";
        i = j + 1;
        return true;
    }

    bool heading(const Line& line, std::string_view s, int level, std::string& out) {
        std::string_view text = trim(s.substr(static_cast<std::size_t>(level)));
        // a closing run of # counts only after a space, or as the whole text
        std::size_t run = text.size();
        while (run > 0 && text[run - 1] == '#') --run;
        if (run == 0) text = {};
        else if (run < text.size() && (text[run - 1] == ' ' || text[run - 1] == '\t')) text = trim(text.substr(0, run));
        std::string plain;
        for (const char c : text) if (c != '`' && c != '*') plain += c;
        const std::string base = slug_of(plain);
        std::string slug = base;
        for (int& seen = slugs_[base]; !ids_.insert(slug).second;) slug = base + "-" + std::to_string(++seen);
        if (headings != nullptr) {
            std::string shown;
            for (std::size_t k = 0; k < plain.size(); ++k) {
                if (plain[k] == '\\' && k + 1 < plain.size() && ascii_punct(plain[k + 1])) ++k;
                shown += plain[k];
            }
            headings->push_back(MarkdownHeading{level, slug, std::move(shown)});
        }
        out += "<h" + std::to_string(level) + " id=\"";
        escape_to(out, slug);
        out += "\">";
        if (!inline_text(text, line.number, out)) return false;
        out += "</h" + std::to_string(level) + ">\n";
        return true;
    }

    bool quote(const std::vector<Line>& lines, std::size_t& i, std::string& out) {
        std::vector<Line> inner;
        while (i < lines.size() && !blank(lines[i].text)) {
            std::string_view s = drop_indent(lines[i].text, indent_of(lines[i].text));
            if (s.empty() || s[0] != '>') break;
            s.remove_prefix(1);
            if (!s.empty() && s[0] == ' ') s.remove_prefix(1);
            inner.push_back(Line{s, lines[i].number});
            ++i;
        }
        // a first line [!NOTE], [!TIP] or [!WARNING] makes the quote a callout
        static constexpr std::pair<std::string_view, std::string_view> kCallouts[] = {{"[!NOTE]", "Note"}, {"[!TIP]", "Tip"}, {"[!WARNING]", "Warning"}};
        for (const auto& [mark, title] : kCallouts) {
            if (inner.empty() || trim(inner.front().text) != mark) continue;
            inner.erase(inner.begin());
            std::string kind(title);
            for (char& c : kind) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            out += "<blockquote class=\"callout callout-" + kind + "\">\n<p class=\"callout-title\">" + std::string(title) + "</p>\n";
            if (!blocks(inner, false, out)) return false;
            out += "</blockquote>\n";
            return true;
        }
        out += "<blockquote>\n";
        if (!blocks(inner, false, out)) return false;
        out += "</blockquote>\n";
        return true;
    }

    // the cells of a table row; `\|` stays in its cell as `|`
    static std::vector<std::string> cells_of(std::string_view row) {
        std::string_view s = trim(row);
        if (!s.empty() && s[0] == '|') s.remove_prefix(1);
        if (!s.empty() && s.back() == '|' && !(s.size() >= 2 && s[s.size() - 2] == '\\')) s.remove_suffix(1);
        std::vector<std::string> cells(1);
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (s[k] == '\\' && k + 1 < s.size() && s[k + 1] == '|') {
                cells.back() += '|';
                ++k;
            } else if (s[k] == '|') cells.emplace_back();
            else cells.back() += s[k];
        }
        for (std::string& c : cells) c = std::string(trim(c));
        return cells;
    }

    static bool separator_row(const std::vector<std::string>& cells, std::vector<std::string>& align) {
        for (const std::string& c : cells) {
            if (c.empty()) return false;
            const bool left = c.front() == ':', right = c.back() == ':';
            const std::string_view dashes = std::string_view(c).substr(left ? 1 : 0, c.size() - (left ? 1 : 0) - (right ? 1 : 0));
            if (dashes.empty() || dashes.find_first_not_of('-') != std::string_view::npos) return false;
            align.push_back(left && right ? "center" : right ? "right" : left ? "left" : "");
        }
        return true;
    }

    bool table(const std::vector<Line>& lines, std::size_t& i, std::string& out) {
        const std::vector<std::string> header = cells_of(lines[i].text);
        std::vector<std::string> align;
        if (i + 1 >= lines.size() || !separator_row(cells_of(lines[i + 1].text), align)) return fail(lines[i].number, "a table row without the separator row under its header");
        if (align.size() != header.size()) return fail(lines[i + 1].number, "a separator row of " + std::to_string(align.size()) + " cells under a header of " + std::to_string(header.size()));
        const auto row = [&](const std::vector<std::string>& cells, std::size_t number, const char* tag) {
            out += "<tr>";
            for (std::size_t c = 0; c < cells.size(); ++c) {
                out += std::string("<") + tag;
                if (!align[c].empty()) out += " style=\"text-align: " + align[c] + "\"";
                out += '>';
                if (!inline_text(cells[c], number, out)) return false;
                out += std::string("</") + tag + ">";
            }
            out += "</tr>\n";
            return true;
        };
        out += "<table>\n<thead>\n";
        if (!row(header, lines[i].number, "th")) return false;
        out += "</thead>\n<tbody>\n";
        std::size_t k = i + 2;
        for (; k < lines.size(); ++k) {
            const std::string_view s = trim(lines[k].text);
            if (s.empty() || s[0] != '|') break;
            const std::vector<std::string> cells = cells_of(s);
            if (cells.size() != header.size()) return fail(lines[k].number, "a table row of " + std::to_string(cells.size()) + " cells under a header of " + std::to_string(header.size()));
            if (!row(cells, lines[k].number, "td")) return false;
        }
        out += "</tbody>\n</table>\n";
        i = k;
        return true;
    }

    bool list(const std::vector<Line>& lines, std::size_t& i, std::string& out) {
        Marker first;
        (void)list_marker(lines[i].text, first);
        // the items' lines, each relative to its item's text column
        std::vector<std::vector<Line>> items;
        bool tight = true;
        std::size_t k = i;
        while (k < lines.size()) {
            Marker m;
            if (!list_marker(lines[k].text, m) || !same_list(m, first) || m.indent < first.indent || m.indent >= first.content) break;
            items.emplace_back();
            items.back().push_back(Line{lines[k].text.substr(m.offset), lines[k].number});
            ++k;
            while (k < lines.size()) {
                const std::string_view t = lines[k].text;
                if (blank(t)) {
                    std::size_t next = k + 1;
                    while (next < lines.size() && blank(lines[next].text)) ++next;
                    if (next >= lines.size()) { k = next; break; }
                    Marker nm;
                    const bool sibling = list_marker(lines[next].text, nm) && same_list(nm, first) && nm.indent >= first.indent && nm.indent < m.content;
                    if (indent_of(lines[next].text) >= m.content) {
                        tight = false;
                        for (; k < next; ++k) items.back().push_back(Line{std::string_view(), lines[k].number});
                        continue;
                    }
                    if (sibling) {
                        tight = false;
                        k = next;
                    }
                    break;
                }
                const std::size_t ind = indent_of(t);
                Marker nm;
                if (list_marker(t, nm) && ind < m.content) break;
                std::string_view probe = drop_indent(t, ind), info;
                if (ind < m.content && (fence_open(probe, info) > 0 || heading_level(probe) > 0 || probe[0] == '|' || probe[0] == '>')) break;
                items.back().push_back(Line{ind >= m.content ? drop_indent(t, m.content) : trim(t), lines[k].number});
                ++k;
            }
            if (k < lines.size() && blank(lines[k].text)) break;
        }
        out += first.ordered ? (first.start != 1 ? "<ol start=\"" + std::to_string(first.start) + "\">\n" : std::string("<ol>\n")) : std::string("<ul>\n");
        for (const std::vector<Line>& item : items) {
            out += "<li>";
            if (!blocks(item, tight, out)) return false;
            if (out.back() == '\n') out.pop_back();
            out += "</li>\n";
        }
        out += first.ordered ? "</ol>\n" : "</ul>\n";
        i = k;
        return true;
    }

    bool paragraph(const std::vector<Line>& lines, std::size_t& i, bool tight, std::string& out) {
        std::string text;
        const std::size_t number = lines[i].number;
        std::size_t k = i;
        while (k < lines.size() && !blank(lines[k].text)) {
            const std::string_view t = lines[k].text;
            const std::size_t ind = indent_of(t);
            const std::string_view s = drop_indent(t, ind);
            std::vector<std::string> align;
            const bool header = ind < 4 && k + 1 < lines.size() && lines[k + 1].text.find('|') != std::string_view::npos && separator_row(cells_of(lines[k + 1].text), align);
            if (header && s[0] != '|' && s.find('|') != std::string_view::npos) return fail(lines[k].number, "a table row that does not start with |: the manual's tables start every row with |");
            if (k > i) {
                std::string_view info;
                Marker m;
                if (ind < 4 && (fence_open(s, info) > 0 || heading_level(s) > 0 || s[0] == '>' || list_marker(t, m))) break;
                if (header && s[0] == '|') break;
                if (ind < 4 && thematic_break(s)) return fail(lines[k].number, s[0] == '-' ? "a heading underlined with ---: the manual writes # headings" : "a horizontal rule");
                if (ind < 4 && !s.empty() && s.find_first_not_of('=') == std::string_view::npos) return fail(lines[k].number, "a heading underlined with ===: the manual writes # headings");
                text += '\n';
            }
            text += trim(t);
            ++k;
        }
        if (!tight) out += "<p>";
        if (!inline_text(text, number, out)) return false;
        out += tight ? "\n" : "</p>\n";
        i = k;
        return true;
    }

    static std::size_t line_at(std::string_view text, std::size_t first, std::size_t at) { return first + static_cast<std::size_t>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(at), '\n')); }

    // the end of the code span that opens at `at`, npos when it has no closing run
    static std::size_t code_span_end(std::string_view text, std::size_t at) {
        const std::size_t n = run_of(text, at, '`');
        std::size_t k = at + n;
        while (k < text.size()) {
            const std::size_t close = text.find('`', k);
            if (close == std::string_view::npos) return std::string_view::npos;
            const std::size_t m = run_of(text, close, '`');
            if (m == n) return close + m;
            k = close + m;
        }
        return std::string_view::npos;
    }

    // the position of `delim` that closes emphasis opened before `from`, skipping escapes and code spans; npos when none
    static std::size_t closer(std::string_view text, std::size_t from, std::string_view delim) {
        std::size_t k = from;
        while (k < text.size()) {
            if (text[k] == '\\') { k += 2; continue; }
            if (text[k] == '`') {
                const std::size_t end = code_span_end(text, k);
                if (end == std::string_view::npos) return std::string_view::npos;
                k = end;
                continue;
            }
            if (text.substr(k).starts_with(delim) && k > from && text[k - 1] != ' ' && text[k - 1] != '\n') {
                const std::size_t after = k + delim.size();
                if (delim.size() == 2 || after >= text.size() || text[after] != '*') return k;
                k = after + run_of(text, after, '*');
                continue;
            }
            if (text[k] == '*') { k += run_of(text, k, '*'); continue; }
            ++k;
        }
        return std::string_view::npos;
    }

    // whether a run of _ after a word's end closes one opened before `from`, skipping escapes and code spans
    static bool underscore_closes(std::string_view text, std::size_t from) {
        for (std::size_t k = from; k < text.size();) {
            if (text[k] == '\\') { k += 2; continue; }
            if (text[k] == '`') {
                const std::size_t end = code_span_end(text, k);
                if (end == std::string_view::npos) return false;
                k = end;
                continue;
            }
            if (text[k] != '_') { ++k; continue; }
            const std::size_t n = run_of(text, k, '_');
            if (k > from && is_alnum(text[k - 1]) && (k + n >= text.size() || !is_alnum(text[k + n]))) return true;
            k += n;
        }
        return false;
    }

    // a link target: a page of the set becomes its page, a web address stays, an anchor is recorded
    bool target(std::string_view raw, std::size_t number, std::string& out) {
        if (raw.starts_with("https://") || raw.starts_with("http://") || raw.starts_with("mailto:")) {
            escape_to(out, raw);
            return true;
        }
        if (raw.starts_with('#')) {
            if (links != nullptr) links->push_back(MarkdownLink{number, {}, {}, std::string(raw.substr(1))});
            escape_to(out, raw);
            return true;
        }
        const std::size_t hash = raw.find('#');
        const std::string page = page_of != nullptr && *page_of ? (*page_of)(raw.substr(0, hash)) : chapter_page_name(raw.substr(0, hash));
        if (page.empty()) return fail(number, "a link to " + std::string(raw) + ", which is no chapter of the manual and no web address");
        if (links != nullptr) links->push_back(MarkdownLink{number, std::string(raw.substr(0, hash)), page, hash == std::string_view::npos ? std::string() : std::string(raw.substr(hash + 1))});
        escape_to(out, page);
        if (hash != std::string_view::npos) escape_to(out, raw.substr(hash));
        return true;
    }

    // ![text](file) at `i`: a picture that links to itself, never in a link and never without a text that says what it shows
    bool picture(std::string_view text, std::size_t first, std::size_t& i, std::string& out, bool in_link) {
        const std::size_t number = line_at(text, first, i);
        if (picture_of == nullptr || !*picture_of || in_link) return fail(number, "an image");
        const std::size_t middle = text.find("](", i + 2);
        const std::size_t close = middle == std::string_view::npos ? middle : text.find(')', middle + 2);
        if (close == std::string_view::npos) return fail(number, "a picture that is not written ![text](file)");
        std::string alt(text.substr(i + 2, middle - i - 2));
        std::replace(alt.begin(), alt.end(), '\n', ' ');
        if (trim(alt).empty()) return fail(number, "a picture without alternative text");
        const std::string file(text.substr(middle + 2, close - middle - 2));
        const MarkdownPicture shown = (*picture_of)(file);
        if (shown.address.empty()) return fail(number, "a picture " + file + ", which is not there");
        if (images != nullptr) images->push_back(MarkdownImage{number, file, alt});
        std::string address;
        escape_to(address, shown.address);
        out += "<a class=\"picture\" href=\"" + address + "\"><img src=\"" + address + "\" alt=\"";
        escape_to(out, alt);
        out += "\" width=\"" + std::to_string(shown.width) + "\" height=\"" + std::to_string(shown.height) + "\" loading=\"lazy\"></a>";
        i = close + 1;
        return true;
    }

    bool inline_text(std::string_view text, std::size_t first, std::string& out, bool in_link = false) {
        if (inline_depth_ > kMaxNesting) return fail(first, "emphasis and links nested deeper than " + std::to_string(kMaxNesting) + " levels");
        ++inline_depth_;
        const bool ok = inline_at(text, first, out, in_link);
        --inline_depth_;
        return ok;
    }

    bool inline_at(std::string_view text, std::size_t first, std::string& out, bool in_link) {
        std::size_t i = 0;
        while (i < text.size()) {
            const char c = text[i];
            if (c == '\\' && i + 1 < text.size() && ascii_punct(text[i + 1])) {
                escape_to(out, text.substr(i + 1, 1));
                i += 2;
                continue;
            }
            if (c == '`') {
                const std::size_t n = run_of(text, i, '`'), end = code_span_end(text, i);
                if (end == std::string_view::npos) return fail(line_at(text, first, i), "a code span without its closing backticks");
                std::string code(text.substr(i + n, end - n - i - n));
                std::replace(code.begin(), code.end(), '\n', ' ');
                if (code.size() >= 2 && code.front() == ' ' && code.back() == ' ' && code.find_first_not_of(' ') != std::string::npos) code = code.substr(1, code.size() - 2);
                out += "<code>";
                escape_to(out, code);
                out += "</code>";
                i = end;
                continue;
            }
            if (c == '!' && i + 1 < text.size() && text[i + 1] == '[') {
                if (!picture(text, first, i, out, in_link)) return false;
                continue;
            }
            if (c == '[' && !in_link) {
                std::size_t depth = 0, k = i;
                for (; k < text.size(); ++k) {
                    if (text[k] == '\\') { ++k; continue; }
                    if (text[k] == '`') {
                        const std::size_t end = code_span_end(text, k);
                        if (end == std::string_view::npos) break;
                        k = end - 1;
                        continue;
                    }
                    if (text[k] == '[') ++depth;
                    else if (text[k] == ']' && --depth == 0) break;
                }
                if (k + 1 < text.size() && text[k] == ']' && text[k + 1] == '(') {
                    const std::size_t close = text.find(')', k + 2);
                    const std::string_view dest = close == std::string_view::npos ? std::string_view() : text.substr(k + 2, close - k - 2);
                    if (close == std::string_view::npos) return fail(line_at(text, first, i), "a link without the ) that ends its target");
                    if (dest.find_first_of(" \t\n") != std::string_view::npos) return fail(line_at(text, first, i), "a link with a title or a space in its target: the manual writes [text](target)");
                    if (dest.find('(') != std::string_view::npos) return fail(line_at(text, first, i), "a link target with parentheses: write them as %28 and %29");
                    if (!dest.empty()) {
                        out += "<a href=\"";
                        if (!target(dest, line_at(text, first, i), out)) return false;
                        out += "\">";
                        if (!inline_text(text.substr(i + 1, k - i - 1), line_at(text, first, i + 1), out, true)) return false;
                        out += "</a>";
                        i = close + 1;
                        continue;
                    }
                }
                out += '[';
                ++i;
                continue;
            }
            if (c == '<') {
                if (const std::string_view html = raw_html(text.substr(i)); !html.empty()) return fail(line_at(text, first, i), std::string(html));
            }
            if (c == '&') {
                std::size_t k = i + 1;
                if (k < text.size() && text[k] == '#') ++k;
                const std::size_t name = k;
                while (k < text.size() && k - name < 32 && is_alnum(text[k])) ++k;
                if (k > name && k < text.size() && text[k] == ';') return fail(line_at(text, first, i), "an HTML entity (" + std::string(text.substr(i, k + 1 - i)) + "): the manual writes the character itself");
            }
            if (c == '~' && run_of(text, i, '~') >= 2) return fail(line_at(text, first, i), "strikethrough with ~~");
            if (c == '_') {
                const std::size_t n = run_of(text, i, '_');
                const bool opens = (i == 0 || !is_alnum(text[i - 1])) && i + n < text.size() && is_alnum(text[i + n]);
                if (opens && underscore_closes(text, i + n)) return fail(line_at(text, first, i), "emphasis with _: the manual writes *em* and **strong**");
                out.append(n, '_');
                i += n;
                continue;
            }
            if (c == '<' && !in_link) {
                const std::size_t close = text.find('>', i);
                const std::string_view inside = close == std::string_view::npos ? std::string_view() : text.substr(i + 1, close - i - 1);
                if ((inside.starts_with("https://") || inside.starts_with("http://")) && inside.find_first_of(" \t\n<") == std::string_view::npos) {
                    out += "<a href=\"";
                    escape_to(out, inside);
                    out += "\">";
                    escape_to(out, inside);
                    out += "</a>";
                    i = close + 1;
                    continue;
                }
            }
            if (c == '*') {
                const std::size_t n = run_of(text, i, '*');
                const std::string_view delim = n >= 2 ? "**" : "*";
                const std::size_t open_end = i + delim.size();
                if (open_end < text.size() && text[open_end] != ' ' && text[open_end] != '\n') {
                    const std::size_t end = closer(text, open_end, delim);
                    if (end != std::string_view::npos) {
                        const char* tag = delim.size() == 2 ? "strong" : "em";
                        out += std::string("<") + tag + ">";
                        if (!inline_text(text.substr(open_end, end - open_end), line_at(text, first, open_end), out, in_link)) return false;
                        out += std::string("</") + tag + ">";
                        i = end + delim.size();
                        continue;
                    }
                }
                out.append(n, '*');
                i += n;
                continue;
            }
            escape_to(out, text.substr(i, 1));
            ++i;
        }
        return true;
    }
};

constexpr std::string_view kStylesheet = "manual.css";

}  // namespace

std::string markdown_table_cell(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '|') out += '\\';
        out += c;
    }
    return out;
}

std::string chapter_page_name(std::string_view file) {
    if (file == "00-index.md") return "index.html";
    if (file.size() < 7 || !file.ends_with(".md") || std::isdigit(static_cast<unsigned char>(file[0])) == 0 || std::isdigit(static_cast<unsigned char>(file[1])) == 0 || file[2] != '-') return {};
    const std::string_view stem = file.substr(3, file.size() - 6);
    if (stem.empty()) return {};
    for (const char c : stem)
        if (!(std::islower(static_cast<unsigned char>(c)) != 0 || std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '-')) return {};
    return std::string(file.substr(0, file.size() - 3)) + ".html";
}

bool markdown_to_body(std::string_view markdown, const MarkdownPageOf& page_of, MarkdownBody& out, MarkdownError& error, const MarkdownPictureOf& picture_of) {
    std::vector<Line> lines;
    std::size_t number = 1;
    for (std::size_t start = 0; start <= markdown.size(); ++number) {
        std::size_t end = markdown.find('\n', start);
        if (end == std::string_view::npos) end = markdown.size();
        std::string_view text = markdown.substr(start, end - start);
        if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
        if (!(end == markdown.size() && text.empty())) lines.push_back(Line{text, number});
        start = end + 1;
    }
    Converter c;
    c.page_of = &page_of;
    c.links = &out.links;
    c.headings = &out.headings;
    c.picture_of = &picture_of;
    c.images = &out.images;
    out.html.clear();
    out.links.clear();
    out.headings.clear();
    out.images.clear();
    if (!c.blocks(lines, false, out.html)) {
        error = c.error;
        return false;
    }
    return true;
}

bool markdown_to_html(std::string_view markdown, std::string_view title, std::string& html, MarkdownError& error, std::vector<MarkdownLink>* chapter_links) {
    MarkdownBody b;
    if (!markdown_to_body(markdown, MarkdownPageOf(), b, error)) return false;
    if (chapter_links != nullptr)
        for (MarkdownLink& l : b.links)
            if (!l.file.empty()) chapter_links->push_back(std::move(l));
    const std::string& body = b.html;
    html = "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>";
    escape_to(html, title);
    html += "</title>\n<link rel=\"stylesheet\" href=\"";
    html += kStylesheet;
    html += "\">\n</head>\n<body>\n<nav><a href=\"index.html\">" + std::string(kProductName) + " manual</a></nav>\n<main>\n";
    html += body;
    html += "</main>\n</body>\n</html>\n";
    return true;
}

namespace {
std::string normalize_lf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        if (text[i] == '\r') out += '\n';
        else out += text[i];
    }
    return out;
}

std::string flatten_markdown_links(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t in_code = 0;
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == '`') {
            std::size_t n = 0;
            while (i + n < s.size() && s[i + n] == '`') ++n;
            if (in_code == 0) in_code = n;
            else if (in_code == n) in_code = 0;
            out.append(s.substr(i, n));
            i += n;
            continue;
        }
        if (in_code == 0 && s[i] == '[') {
            const std::size_t mid = s.find("](", i);
            const std::size_t close = mid == std::string_view::npos ? mid : s.find(')', mid + 2);
            if (close != std::string_view::npos) {
                out += flatten_markdown_links(s.substr(i + 1, mid - i - 1));
                i = close + 1;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

bool starts_non_prose_block(std::string_view s) {
    if (s.starts_with('#') || s.starts_with('|') || s.starts_with("```") || s.starts_with("- ") || s.starts_with("* ") || s.starts_with('>')) return true;
    std::size_t d = 0;
    while (d < s.size() && std::isdigit(static_cast<unsigned char>(s[d])) != 0) ++d;
    return d > 0 && d + 1 < s.size() && s[d] == '.' && s[d + 1] == ' ';
}
}  // namespace

std::string strip_markdown_front_matter(std::string_view markdown) {
    const std::string norm = normalize_lf(markdown);
    std::size_t at = 0;
    const auto line_at_pos = [&](std::size_t pos, std::size_t& next) -> std::string_view {
        const std::size_t end = norm.find('\n', pos);
        if (end == std::string::npos) {
            next = norm.size();
            return std::string_view(norm).substr(pos);
        }
        next = end + 1;
        return std::string_view(norm).substr(pos, end - pos);
    };
    std::size_t next = 0;
    if (at < norm.size() && trim(line_at_pos(at, next)) == "---") {
        std::size_t scan = next;
        while (scan < norm.size()) {
            std::size_t after = 0;
            if (trim(line_at_pos(scan, after)) == "---") {
                at = after;
                break;
            }
            scan = after;
        }
    }
    while (at < norm.size()) {
        std::size_t after = 0;
        if (!trim(line_at_pos(at, after)).empty()) break;
        at = after;
    }
    std::string out = norm.substr(at);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    if (!out.empty()) out += '\n';
    return out;
}

std::string first_markdown_sentence(std::string_view markdown) {
    const std::string body = strip_markdown_front_matter(markdown);
    std::string para;
    for (std::size_t at = 0; at < body.size();) {
        const std::size_t end = std::min(body.find('\n', at), body.size());
        const std::string_view s = trim(std::string_view(body).substr(at, end - at));
        at = end + 1;
        if (para.empty()) {
            if (s.empty() || s.starts_with("# ")) continue;
            if (starts_non_prose_block(s)) return {};
            para.assign(s);
        } else {
            if (s.empty() || starts_non_prose_block(s)) break;
            para += ' ';
            para.append(s);
        }
    }
    if (para.empty()) return {};
    const std::string flat = flatten_markdown_links(para);
    std::size_t in_code = 0;
    for (std::size_t i = 0; i < flat.size();) {
        if (flat[i] == '`') {
            std::size_t n = 0;
            while (i + n < flat.size() && flat[i + n] == '`') ++n;
            if (in_code == 0) in_code = n;
            else if (in_code == n) in_code = 0;
            i += n;
            continue;
        }
        if (in_code == 0 && (flat[i] == '.' || flat[i] == '!' || flat[i] == '?')) {
            std::size_t j = i + 1;
            while (j < flat.size() && (flat[j] == '"' || flat[j] == ')')) ++j;
            if (j == flat.size() || flat[j] == ' ') {
                const std::string_view prefix(flat.data(), i + 1);
                if (!prefix.ends_with("e.g.") && !prefix.ends_with("i.e.") && !prefix.ends_with(" vs.")) return std::string(trim(std::string_view(flat).substr(0, j)));
            }
        }
        ++i;
    }
    return std::string(trim(flat));
}

std::string build_llms_index(std::string_view version, std::span<const LlmsPage> pages, std::string_view reference) {
    struct Group {
        std::string_view id, title;
    };
    const Group groups[] = {{"getting-started", "Getting started"}, {"user-guide", "User guide"}, {"api", "API reference"}, {"reference", reference}};
    std::string out = "# " + std::string(kProductName);
    if (!version.empty()) {
        out += ' ';
        out.append(version);
    }
    out += "\n\n> Native C++23 game engine with C# gameplay on .NET 10, an offline editor, Blender integration and cross-platform builds. This index links the Markdown of every guide, API page and manual chapter; [llms-full.txt](llms-full.txt) holds the complete documentation in one file.\n";
    for (const Group& g : groups) {
        bool header = false;
        for (const LlmsPage& p : pages) {
            if (p.group != g.id) continue;
            if (!header) {
                out += "\n## ";
                out.append(g.title);
                out += "\n\n";
                header = true;
            }
            std::string desc = !p.summary.empty() ? p.summary : first_markdown_sentence(p.markdown);
            if (desc.empty()) desc = "Reference for " + p.title + ".";
            out += "- [" + p.title + "](" + p.path + "): " + desc + "\n";
        }
    }
    return out;
}

std::string build_llms_full(std::string_view version, std::span<const LlmsPage> pages) {
    std::string out = "# " + std::string(kProductName);
    if (!version.empty()) {
        out += ' ';
        out.append(version);
    }
    out += "\n\n> Complete offline documentation for " + std::string(kProductName) + ": guides, API reference and manual in reading order.\n";
    for (const LlmsPage& p : pages) {
        const std::string body = strip_markdown_front_matter(p.markdown);
        out += "\n---\n\n";
        const std::size_t nl = body.find('\n');
        const std::string_view first_line = nl == std::string::npos ? std::string_view(body) : std::string_view(body).substr(0, nl);
        if (first_line.starts_with("# ")) {
            out.append(first_line);
            out += "\n\nPath: `" + p.path + "`\n";
            if (nl != std::string::npos) {
                std::size_t rest = nl + 1;
                while (rest < body.size() && body[rest] == '\n') ++rest;
                if (rest < body.size()) {
                    out += '\n';
                    out.append(body.data() + rest, body.size() - rest);
                }
            }
        } else {
            out += "# " + p.title + "\n\nPath: `" + p.path + "`\n";
            if (!body.empty()) {
                out += '\n';
                out += body;
            }
        }
        if (!out.empty() && out.back() != '\n') out += '\n';
    }
    return out;
}

}  // namespace jage::core
