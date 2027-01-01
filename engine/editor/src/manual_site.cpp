// The documentation portal: guides, API pages and the engine reference as one offline three-column site (manual 14, "The documentation portal").
#include "manual_site.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "manual_site_assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/markdown.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor::manual_site {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kChapterIndex = "chapters.json";
constexpr std::string_view kLearnIndex = "learn-index.json";
constexpr std::string_view kLlmsIndex = "llms.txt";
constexpr std::string_view kLlmsFull = "llms-full.txt";
constexpr std::string_view kCsharpMarkdown = "api/csharp.md";

enum class Kind { Home, Guide, Api, Reference, Chapter };

struct Group {
    std::string_view id, title;
};
constexpr Group kGroups[] = {{"getting-started", "Getting started"}, {"user-guide", "User guide"}, {"api", "API reference"}, {"reference", {}}};
constexpr std::string_view kEngineReference = "Engine reference", kUserManual = "Manual";
constexpr std::string_view kLevels[] = {"beginner", "intermediate", "advanced"};

struct Page {
    Kind kind = Kind::Home;
    std::string source, page, title, group;
    int number = -1;
    std::string id, summary, level, rel_md, raw_md;
    std::int64_t minutes = 0;
    core::MarkdownBody body;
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

std::string escaped(std::string_view s) {
    std::string out;
    escape_to(out, s);
    return out;
}

bool write_if_changed(const std::string& file, std::string_view text) {
    std::string old;
    if (platform::read_text(file, old) && old == text) return true;
    return platform::write_text(file, text);
}

std::string_view trim(std::string_view s) {
    const std::size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string_view::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

// "# 14 - Editor shell" gives "14 - Editor shell"; a page without a first heading takes `fallback`
std::string first_heading(std::string_view text, std::string_view fallback) {
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = trim(text.substr(at, end - at));
        if (line.starts_with("# ")) return std::string(trim(line.substr(2)));
        if (!line.empty()) break;
        at = end + 1;
    }
    return std::string(fallback);
}

std::string without_number(const std::string& heading, int number) {
    const std::string padded = (number < 10 ? "0" : "") + std::to_string(number) + " - ", bare = std::to_string(number) + " - ";
    if (heading.starts_with(padded)) return heading.substr(padded.size());
    if (heading.starts_with(bare)) return heading.substr(bare.size());
    return heading;
}

bool slug_name(std::string_view stem) {
    if (stem.empty()) return false;
    return std::all_of(stem.begin(), stem.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)) != 0 || std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '-'; });
}

// the page of a file of one folder: a chapter, a guide (NN-name.md) or an API page (name.md); empty for any other name
std::string page_in(Kind folder, std::string_view file) {
    if (!file.ends_with(".md")) return {};
    if (folder == Kind::Chapter) return file == "00-index.md" ? std::string("reference.html") : core::chapter_page_name(file);
    if (folder == Kind::Guide) return file != "00-index.md" && !core::chapter_page_name(file).empty() ? "guide-" + std::string(file.substr(0, file.size() - 3)) + ".html" : std::string();
    const std::string_view stem = file.substr(0, file.size() - 3);
    return slug_name(stem) ? "api-" + std::string(stem) + ".html" : std::string();
}

// a link's file as written in a page of `from`: a name of the same folder or ../manual/, ../guides/, ../api/
std::string resolve(Kind from, std::string_view file) {
    const Kind own = from == Kind::Reference ? Kind::Chapter : from;
    if (file.find('/') == std::string_view::npos) return page_in(own, file);
    constexpr std::pair<std::string_view, Kind> kFolders[] = {{"../manual/", Kind::Chapter}, {"../guides/", Kind::Guide}, {"../api/", Kind::Api}};
    for (const auto& [prefix, kind] : kFolders)
        if (file.starts_with(prefix) && file.substr(prefix.size()).find('/') == std::string_view::npos) return page_in(kind, file.substr(prefix.size()));
    return {};
}

// a guide's picture as its Markdown names it: pictures/NN/name.png beside the guides
bool picture_name(std::string_view file) {
    constexpr std::string_view kFolder = "pictures/";
    if (!file.starts_with(kFolder) || !file.ends_with(".png")) return false;
    const std::string_view rest = file.substr(kFolder.size());
    const auto digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
    return rest.size() > 7 && digit(rest[0]) && digit(rest[1]) && rest[2] == '/' && slug_name(rest.substr(3, rest.size() - 7));
}

// its address from the portal and half its pixels, as the pictures are drawn with two to a point
core::MarkdownPicture picture_in(std::string_view guides, std::string_view markdown, std::string_view file) {
    std::string bytes;
    if (!picture_name(file) || !platform::read_text(platform::join(guides, file), bytes) || bytes.size() < 24 || !bytes.starts_with(std::string_view("\x89PNG\r\n\x1a\n", 8))) return {};
    const auto number = [&](std::size_t at) {
        std::size_t v = 0;
        for (std::size_t k = at; k < at + 4; ++k) v = v * 256 + static_cast<unsigned char>(bytes[k]);
        return v;
    };
    return {std::string(markdown) + "guides/" + std::string(file), number(16) / 2, number(20) / 2};
}

// a guide's front matter between two --- lines: blanked in `text` so that lines keep their numbers
bool front_matter(std::string& text, const std::string& file, Page& p, std::vector<std::string>& errors) {
    std::size_t at = 0, line = 1;
    const auto next = [&](std::string& out) {
        if (at >= text.size()) return false;
        const std::size_t end = std::min(text.find('\n', at), text.size());
        out = std::string(trim(std::string_view(text).substr(at, end - at)));
        for (std::size_t k = at; k < end; ++k) text[k] = ' ';
        at = end + 1;
        ++line;
        return true;
    };
    std::string l;
    if (!next(l) || l != "---") {
        errors.push_back(file + ":1: a guide starts with its front matter (---, title, summary, category, level, minutes, ---)");
        return false;
    }
    std::map<std::string, std::string> keys;
    bool closed = false;
    while (next(l)) {
        if (l == "---") {
            closed = true;
            break;
        }
        const std::size_t colon = l.find(':');
        if (colon == std::string_view::npos) {
            errors.push_back(file + ":" + std::to_string(line - 1) + ": a front matter line without key: value");
            return false;
        }
        keys[std::string(trim(std::string_view(l).substr(0, colon)))] = std::string(trim(std::string_view(l).substr(colon + 1)));
    }
    if (!closed) {
        errors.push_back(file + ":1: front matter without its closing ---");
        return false;
    }
    for (const char* key : {"title", "summary", "category", "level", "minutes"})
        if (keys[key].empty()) {
            errors.push_back(file + ":1: front matter without " + key);
            return false;
        }
    p.title = keys["title"];
    p.summary = keys["summary"];
    p.group = keys["category"];
    p.level = keys["level"];
    if (p.group != kGroups[0].id && p.group != kGroups[1].id) {
        errors.push_back(file + ":1: category " + p.group + " is neither getting-started nor user-guide");
        return false;
    }
    if (std::find(std::begin(kLevels), std::end(kLevels), p.level) == std::end(kLevels)) {
        errors.push_back(file + ":1: level " + p.level + " is not beginner, intermediate or advanced");
        return false;
    }
    const std::string& m = keys["minutes"];
    std::int64_t minutes = 0;
    for (const char c : m) minutes = std::isdigit(static_cast<unsigned char>(c)) != 0 && m.size() <= 3 ? minutes * 10 + (c - '0') : -1000;
    if (minutes < 1) {
        errors.push_back(file + ":1: minutes " + m + " is no whole number from 1 to 999");
        return false;
    }
    p.minutes = minutes;
    return true;
}

// `reference`: the title of the chapters' group, kEngineReference or kUserManual
std::string group_title(std::string_view id, std::string_view reference) {
    for (const Group& g : kGroups)
        if (g.id == id) return std::string(g.title.empty() ? reference : g.title);
    return {};
}

std::string level_title(std::string_view level) {
    std::string s(level);
    if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

// the pages of a folder, sorted by name; a missing folder is an error only when it was named
bool read_folder(std::string_view dir, Kind kind, std::string_view reference, std::vector<Page>& pages, std::vector<std::string>& errors, std::string_view made = {}, std::string_view markdown = {}) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) {
        errors.push_back("cannot read the folder " + std::string(dir));
        return false;
    }
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".md") || e.name == made) continue;
        const std::string file = platform::join(dir, e.name), page = page_in(kind, e.name);
        if (page.empty()) {
            errors.push_back(file + ": " + (kind == Kind::Api ? "an API page is named name.md (lowercase letters, digits and -)" : "a page is named NN-name.md (lowercase letters, digits and -)"));
            continue;
        }
        std::string text;
        if (!platform::read_text(file, text)) {
            errors.push_back(file + ": cannot read it");
            continue;
        }
        Page p;
        p.kind = kind == Kind::Chapter && e.name == "00-index.md" ? Kind::Reference : kind;
        p.source = file;
        p.page = page;
        p.id = e.name.substr(0, e.name.size() - 3);
        p.raw_md.reserve(text.size());
        for (std::size_t k = 0; k < text.size(); ++k) {
            if (text[k] == '\r' && k + 1 < text.size() && text[k + 1] == '\n') continue;
            p.raw_md += text[k] == '\r' ? '\n' : text[k];
        }
        if (kind == Kind::Guide) {
            p.rel_md = "guides/" + e.name;
            if (!front_matter(text, file, p, errors)) continue;
        } else if (kind == Kind::Api) {
            p.group = "api";
            p.rel_md = "api/" + e.name;
            p.title = first_heading(text, p.id);
        } else {
            p.group = "reference";
            p.rel_md = "manual/" + e.name;
            if (p.kind == Kind::Reference) p.title = reference;
            else {
                p.number = (e.name[0] - '0') * 10 + (e.name[1] - '0');
                p.title = without_number(first_heading(text, e.name), p.number);
            }
        }
        core::MarkdownError err;
        const Kind from = p.kind;
        std::string missing;
        core::MarkdownPictureOf picture;
        if (kind == Kind::Guide)
            picture = [dir, markdown, &missing](std::string_view f) {
                core::MarkdownPicture shown = picture_in(dir, markdown, f);
                if (shown.address.empty()) missing = f;
                return shown;
            };
        if (!core::markdown_to_body(text, [from](std::string_view f) { return resolve(from, f); }, p.body, err, picture)) {
            errors.push_back(file + ":" + std::to_string(err.line) + (missing.empty() ? ": " + err.what + " is outside the manual's Markdown" : ": the picture " + missing + " is not there"));
            continue;
        }
        pages.push_back(std::move(p));
    }
    return true;
}

std::string card(const Page& p, std::string_view kicker, std::string_view text) {
    std::string s = "<a class=\"card\" href=\"" + escaped(p.page) + "\"><span class=\"card-kicker\">";
    escape_to(s, kicker);
    s += "</span><span class=\"card-title\">" + escaped(p.title) + "</span>";
    if (!text.empty()) s += "<span class=\"card-text\">" + escaped(text) + "</span>";
    return s + "</a>\n";
}

std::string guide_kicker(const Page& p) { return level_title(p.level) + " \xC2\xB7 " + std::to_string(p.minutes) + " min"; }

// the portal's home: the guides as cards, then the references
Page home_page(const std::vector<Page>& pages, bool public_pages) {
    Page h;
    h.kind = Kind::Home;
    h.page = "index.html";
    h.title = std::string(core::kProductName) + " documentation";
    std::string& s = h.body.html;
    s = "<h1 id=\"documentation\">" + h.title + "</h1>\n<p class=\"lead\">Make games with the editor, Blender and C#. Start with the first guide, then pick the topic you need.</p>\n";
    h.body.headings.push_back(core::MarkdownHeading{1, "documentation", h.title});
    const auto section = [&](std::string_view id, std::string_view title, std::string cards) {
        if (cards.empty()) return;
        s += "<h2 id=\"" + std::string(id) + "\">" + std::string(title) + "</h2>\n<div class=\"cards\">\n" + cards + "</div>\n";
        h.body.headings.push_back(core::MarkdownHeading{2, std::string(id), std::string(title)});
    };
    std::string start, guides, reference;
    std::size_t chapters = 0;
    for (const Page& p : pages) {
        if (p.kind == Kind::Guide) (p.group == "getting-started" ? start : guides) += card(p, guide_kicker(p), p.summary);
        if (p.kind == Kind::Chapter) ++chapters;
    }
    for (const Page& p : pages) {
        if (p.kind == Kind::Reference && public_pages) reference += card(p, "Manual", "One chapter for each part of the engine, " + std::to_string(chapters) + " in all.");
        if (p.kind == Kind::Reference && !public_pages) reference += card(p, "C++ and internals", "The engine's subsystems chapter by chapter, " + std::to_string(chapters) + " chapters for engine and tool developers.");
        if (p.kind == Kind::Api) reference += card(p, "API reference", {});
    }
    section("start-here", "Start here", start);
    section("guides", "Guides", guides);
    section("reference", "Reference", reference);
    return h;
}

// a reference index for a manual folder without 00-index.md
Page reference_page(const std::vector<Page>& pages, std::string_view title) {
    Page r;
    r.kind = Kind::Reference;
    r.page = "reference.html";
    r.title = title;
    r.group = "reference";
    r.rel_md = "manual/00-index.md";
    r.raw_md = "# " + r.title + "\n\n";
    r.body.html = "<h1 id=\"engine-reference\">" + r.title + "</h1>\n<ul>\n";
    r.body.headings.push_back(core::MarkdownHeading{1, "engine-reference", r.title});
    for (const Page& p : pages)
        if (p.kind == Kind::Chapter) {
            r.body.html += "<li><a href=\"" + escaped(p.page) + "\">" + std::to_string(p.number) + " - " + escaped(p.title) + "</a></li>\n";
            r.raw_md += "- [" + std::to_string(p.number) + " - " + p.title + "](" + p.id + ".md)\n";
        }
    r.body.html += "</ul>\n";
    return r;
}

std::string sidebar(const std::vector<Page>& pages, const Page& current, std::string_view reference) {
    std::string s = "<nav class=\"sidebar\" aria-label=\"Documentation\">\n<div class=\"search\"><input class=\"search-input\" type=\"search\" placeholder=\"Search the docs  /\" aria-label=\"Search the docs\" autocomplete=\"off\" spellcheck=\"false\">"
                    "<ul class=\"results\" hidden></ul></div>\n<ul class=\"nav-list home-link\"><li><a href=\"index.html\"";
    if (current.kind == Kind::Home) s += " aria-current=\"page\"";
    s += ">Home</a></li></ul>\n";
    for (const Group& g : kGroups) {
        std::string items;
        for (const Page& p : pages) {
            if (p.group != g.id) continue;
            items += "<li><a href=\"" + escaped(p.page) + "\"";
            if (&p == &current) items += " aria-current=\"page\"";
            items += ">";
            if (p.kind == Kind::Chapter) items += "<span class=\"num\">" + std::string(p.number < 10 ? "0" : "") + std::to_string(p.number) + "</span>";
            items += "<span>" + escaped(p.title) + "</span></a></li>\n";
        }
        if (items.empty()) continue;
        const bool open = g.id == current.group || g.id == "getting-started" || g.id == "user-guide";
        s += std::string("<details") + (open ? " open" : "") + "><summary>" + group_title(g.id, reference) + "</summary>\n<ul class=\"nav-list\">\n" + items + "</ul>\n</details>\n";
    }
    return s + "</nav>\n";
}

// a guide's "Step" sections as cards, and its level and duration under the title
std::string guide_body(const Page& p) {
    const std::string& in = p.body.html;
    std::string out;
    const std::size_t h1 = in.find("</h1>\n");
    std::size_t at = 0;
    if (h1 != std::string::npos) {
        at = h1 + 6;
        out = in.substr(0, at) + "<p class=\"meta\"><span class=\"pill\">" + escaped(level_title(p.level)) + "</span><span class=\"pill\">" + std::to_string(p.minutes) + " min</span></p>\n";
    }
    bool open = false;
    std::size_t h2 = 0;
    std::vector<const core::MarkdownHeading*> twos;
    for (const core::MarkdownHeading& h : p.body.headings)
        if (h.level == 2) twos.push_back(&h);
    while (at < in.size()) {
        const std::size_t next = in.find("<h2 id=\"", at);
        if (next == std::string::npos) {
            out += in.substr(at);
            break;
        }
        out += in.substr(at, next - at);
        if (open) out += "</section>\n";
        open = h2 < twos.size() && twos[h2]->text.starts_with("Step ");
        if (open) out += "<section class=\"step\">\n";
        ++h2;
        const std::size_t end = in.find("</h2>\n", next);
        out += in.substr(next, end + 6 - next);
        at = end + 6;
    }
    if (open) out += "</section>\n";
    return out;
}

std::string render(const std::vector<Page>& pages, std::size_t index, const std::string& nav_html, std::string_view reference, const std::string& markdown) {
    const Page& p = pages[index];
    std::string s = "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>";
    escape_to(s, p.kind == Kind::Home ? p.title : p.title + " - " + std::string(core::kProductName) + " documentation");
    s += "</title>\n<link rel=\"stylesheet\" href=\"manual.css\">\n<script>";
    s += kThemeScript;
    s += "</script>\n</head>\n<body class=\"page-";
    s += p.kind == Kind::Home ? "home" : p.kind == Kind::Guide ? "guide" : p.kind == Kind::Api ? "api" : "reference";
    s += "\">\n<header class=\"topbar\"><button class=\"icon-button menu-toggle\" type=\"button\" aria-label=\"Menu\">Menu</button><a class=\"brand\" href=\"index.html\">" + std::string(core::kProductName) + "<span>Docs</span></a>"
         "<span class=\"spacer\"></span><button class=\"icon-button theme-toggle\" type=\"button\" aria-label=\"Light or dark\">Light / Dark</button></header>\n<div class=\"layout\">\n";
    s += nav_html;
    s += "<main class=\"content\">\n";
    if (p.kind != Kind::Home) s += "<div class=\"crumb\">" + escaped(group_title(p.group, reference)) + "</div>\n";
    s += "<article>\n";
    s += p.kind == Kind::Guide ? guide_body(p) : p.body.html;
    s += "</article>\n<nav class=\"pager\" aria-label=\"Previous and next\">";
    if (index > 0) s += "<a class=\"prev\" href=\"" + escaped(pages[index - 1].page) + "\"><span>Previous</span>" + escaped(pages[index - 1].title) + "</a>";
    if (index + 1 < pages.size()) s += "<a class=\"next\" href=\"" + escaped(pages[index + 1].page) + "\"><span>Next</span>" + escaped(pages[index + 1].title) + "</a>";
    s += "</nav>\n";
    if (p.kind == Kind::Home)
        s += "<footer class=\"portal-footer\">For AI assistants: <a href=\"" + escaped(markdown) + "llms.txt\">llms.txt</a> (index) \xC2\xB7 <a href=\"" + escaped(markdown) +
             "llms-full.txt\">llms-full.txt</a> (full documentation)</footer>\n";
    s += "</main>\n<aside class=\"toc\" aria-label=\"On this page\">";
    std::string toc;
    for (const core::MarkdownHeading& h : p.body.headings)
        if (h.level == 2 || h.level == 3) toc += "<li><a class=\"l" + std::to_string(h.level) + "\" href=\"#" + escaped(h.id) + "\">" + escaped(h.text) + "</a></li>\n";
    if (!toc.empty()) s += "<p>On this page</p>\n<ul>\n" + toc + "</ul>\n";
    s += "</aside>\n</div>\n<script src=\"search-index.js\"></script>\n<script src=\"site.js\"></script>\n</body>\n</html>\n";
    return s;
}

std::vector<std::string> earlier_files(const std::string& dir) {
    std::vector<std::string> out;
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(platform::join(dir, kChapterIndex), text) || !core::json::parse(text, v, perr) || v.type() != Type::Object) return out;
    for (const char* member : {"files", "chapters"}) {
        const Value* list = v.find(member);
        if (list == nullptr || list->type() != Type::Array) continue;
        for (const Value& f : list->as_array()) {
            const Value* page = f.type() == Type::Object ? f.find("page") : &f;
            if (page != nullptr && page->type() == Type::String) {
                const std::string& name = page->as_string();
                const std::size_t slash = name.find('/');
                const bool safe_root = slash == std::string::npos && name != ".." && name.find('\\') == std::string::npos;
                const bool safe_md = slash != std::string::npos && name.find('/', slash + 1) == std::string::npos && name.find('\\') == std::string::npos && name.find("..") == std::string::npos &&
                                     (name.starts_with("guides/") || name.starts_with("api/") || name.starts_with("manual/"));
                const bool safe_picture = name.starts_with("guides/") && picture_name(std::string_view(name).substr(7));
                if (safe_root || safe_md || safe_picture) out.push_back(name);
            }
        }
    }
    return out;
}

}  // namespace

int write(const Sources& sources, std::string_view out) {
    const std::string_view reference = sources.public_pages ? kUserManual : kEngineReference;
    std::vector<std::string> errors;
    std::vector<Page> guides, api, manual;
    // what names the Markdown's folder from the portal: empty for the copies in it
    const std::string markdown = sources.markdown.empty() ? std::string() : sources.markdown + "/";
    if (!sources.guides.empty()) (void)read_folder(sources.guides, Kind::Guide, reference, guides, errors, {}, markdown);
    // with --markdown the C# page of the run before lies among the API pages
    if (!sources.api.empty()) (void)read_folder(sources.api, Kind::Api, reference, api, errors, sources.csharp.empty() ? std::string_view() : kCsharpMarkdown.substr(4));
    if (!read_folder(sources.manual, Kind::Chapter, reference, manual, errors)) {
        for (const std::string& e : errors) std::printf("%s\n", e.c_str());
        return 1;
    }
    const std::string dir = platform::normalize(out);
    if (!platform::create_directories(dir)) {
        std::printf("cannot make the folder %s\n", dir.c_str());
        return 1;
    }
    const std::vector<std::string> earlier = earlier_files(dir);
    // reading order: the guides by category, the API pages, the reference's index, its chapters
    std::vector<Page> pages;
    for (const Group& g : kGroups)
        for (Page& p : guides)
            if (p.group == g.id) pages.push_back(std::move(p));
    if (!sources.csharp.empty()) {
        Page p;
        p.kind = Kind::Api;
        p.group = "api";
        p.id = "csharp";
        p.page = "api-csharp.html";
        p.title = "C# API";
        p.rel_md = std::string(kCsharpMarkdown);
        p.source = sources.csharp.front();
        std::string error;
        if (csharp_api_body(sources.csharp, p.body, error, &p.raw_md)) api.insert(api.begin(), std::move(p));
        else errors.push_back(error);
    }
    for (Page& p : api) pages.push_back(std::move(p));
    const bool have_reference = std::any_of(manual.begin(), manual.end(), [](const Page& p) { return p.kind == Kind::Reference; });
    if (!have_reference) pages.push_back(reference_page(manual, reference));
    std::stable_partition(manual.begin(), manual.end(), [](const Page& p) { return p.kind == Kind::Reference; });
    std::stable_sort(manual.begin() + (have_reference ? 1 : 0), manual.end(), [](const Page& a, const Page& b) { return a.number < b.number; });
    for (Page& p : manual) pages.push_back(std::move(p));
    pages.insert(pages.begin(), home_page(pages, sources.public_pages));
    // every link reaches a page of the portal, and every anchor a heading of that page
    std::map<std::string, std::set<std::string>> ids;
    for (const Page& p : pages)
        for (const core::MarkdownHeading& h : p.body.headings) ids[p.page].insert(h.id);
    for (const Page& p : pages) ids[p.page];
    for (const Page& p : pages) {
        for (const core::MarkdownLink& l : p.body.links) {
            const std::string page = l.file.empty() ? p.page : l.page;
            const auto it = ids.find(page);
            const std::string where = p.source + ":" + std::to_string(l.line) + ": a link to " + l.file;
            if (it == ids.end()) {
                const bool chapter = page.size() > 3 && std::isdigit(static_cast<unsigned char>(page[0])) != 0;
                errors.push_back(where + (chapter ? ", a chapter the folder does not hold" : page.starts_with("guide-") ? ", a guide the folder does not hold" : ", a page the portal does not hold"));
            } else if (!l.anchor.empty() && it->second.count(l.anchor) == 0) {
                errors.push_back(where + "#" + l.anchor + ", an anchor that page does not hold");
            }
        }
    }
    std::vector<std::string> written{std::string(kChapterIndex), std::string(kLearnIndex), "manual.css", "site.js", "search-index.js"};
    if (markdown.empty()) written.insert(written.end(), {std::string(kLlmsIndex), std::string(kLlmsFull)});
    std::vector<core::LlmsPage> llms_pages;
    std::set<std::string> made_dirs;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        const std::string html = render(pages, i, sidebar(pages, pages[i], reference), reference, markdown);
        if (!write_if_changed(platform::join(dir, pages[i].page), html)) errors.push_back("cannot write " + platform::join(dir, pages[i].page));
        written.push_back(pages[i].page);
        if (pages[i].kind != Kind::Home && !pages[i].rel_md.empty()) {
            // the C# reference exists as Markdown only here, so the linked folder gets it too
            if (markdown.empty() || pages[i].rel_md == kCsharpMarkdown) {
                const std::string file = platform::normalize(platform::join(dir, markdown + pages[i].rel_md));
                const std::string folder(platform::parent_path(file));
                if (made_dirs.insert(folder).second && !platform::create_directories(folder)) errors.push_back("cannot make the folder " + folder);
                if (!write_if_changed(file, pages[i].raw_md)) errors.push_back("cannot write " + file);
                if (markdown.empty()) written.push_back(pages[i].rel_md);
            }
            std::string llms_title = pages[i].title;
            if (pages[i].kind == Kind::Chapter) llms_title = std::string(pages[i].number < 10 ? "0" : "") + std::to_string(pages[i].number) + " - " + pages[i].title;
            llms_pages.push_back(core::LlmsPage{pages[i].group, std::move(llms_title), pages[i].rel_md, pages[i].summary, core::strip_markdown_front_matter(pages[i].raw_md)});
        }
    }
    // the pictures the guides name, beside the Markdown that names them
    std::set<std::string> pictures;
    for (const Page& p : pages)
        for (const core::MarkdownImage& image : p.body.images) pictures.insert(image.file);
    for (const std::string& f : pictures) {
        const std::string file = platform::normalize(platform::join(dir, markdown + "guides/" + f));
        const std::string folder(platform::parent_path(file));
        std::string bytes;
        if (made_dirs.insert(folder).second && !platform::create_directories(folder)) errors.push_back("cannot make the folder " + folder);
        if (!platform::read_text(platform::join(sources.guides, f), bytes) || !write_if_changed(file, bytes)) errors.push_back("cannot write " + file);
        if (markdown.empty()) written.push_back("guides/" + f);
    }
    // the search: every page's title and its second- and third-level headings, as a script that file:// pages can load
    Array search;
    for (const Page& p : pages) {
        const std::string group = p.kind == Kind::Home ? std::string("Home") : group_title(p.group, reference);
        search.emplace_back(Value(Array{Value(p.title), Value(p.page), Value(""), Value(""), Value(group)}));
        for (const core::MarkdownHeading& h : p.body.headings)
            if (h.level == 2 || h.level == 3) search.emplace_back(Value(Array{Value(p.title), Value(p.page), Value(h.text), Value(h.id), Value(group)}));
    }
    Array chapter_list, guide_list, api_list, files;
    for (const Page& p : pages) {
        if (p.kind == Kind::Chapter) chapter_list.emplace_back(Value(Object{{"number", Value(p.number)}, {"title", Value(p.title)}, {"page", Value(p.page)}}));
        if (p.kind == Kind::Api) api_list.emplace_back(Value(Object{{"id", Value(p.id)}, {"title", Value(p.title)}, {"page", Value(p.page)}}));
        if (p.kind == Kind::Guide) {
            Array steps;
            for (const core::MarkdownHeading& h : p.body.headings)
                if (h.level == 2 && h.text.starts_with("Step ")) steps.emplace_back(Value(h.text));
            guide_list.emplace_back(Value(Object{{"id", Value(p.id)}, {"title", Value(p.title)}, {"summary", Value(p.summary)}, {"category", Value(p.group)}, {"level", Value(p.level)},
                                                 {"minutes", Value(p.minutes)}, {"page", Value(p.page)}, {"steps", Value(std::move(steps))}}));
        }
    }
    for (const std::string& f : written) files.emplace_back(Value(f));
    const std::size_t counts[] = {guide_list.size(), api_list.size(), chapter_list.size()};
    Array categories;
    for (const Group& g : kGroups) categories.emplace_back(Value(Object{{"id", Value(g.id)}, {"title", Value(group_title(g.id, reference))}}));
    const Value chapter_index(Object{{"format", Value("jage-manual")}, {"version", Value(1)}, {"chapters", Value(chapter_list)}, {"files", Value(std::move(files))}});
    const Value learn(Object{{"format", Value("jage-learn")}, {"version", Value(1)}, {"home", Value("index.html")}, {"reference", Value("reference.html")},
                             {"llms", Value(markdown + std::string(kLlmsIndex))}, {"llms_full", Value(markdown + std::string(kLlmsFull))}, {"categories", Value(std::move(categories))},
                             {"guides", Value(std::move(guide_list))}, {"api", Value(std::move(api_list))}, {"chapters", Value(std::move(chapter_list))}});
    const std::pair<std::string, std::string> files_out[] = {{std::string(kChapterIndex), core::json::write(chapter_index) + "\n"},
                                                                  {std::string(kLearnIndex), core::json::write(learn) + "\n"},
                                                                  {markdown + std::string(kLlmsIndex), core::build_llms_index(core::version_name(), llms_pages, reference)},
                                                                  {markdown + std::string(kLlmsFull), core::build_llms_full(core::version_name(), llms_pages)},
                                                                  {"manual.css", std::string(stylesheet())},
                                                                  {"site.js", std::string(site_script())},
                                                                  {"search-index.js", "window.JAGE_SEARCH = " + core::json::write(Value(std::move(search))) + ";\n"}};
    for (const auto& [name, text] : files_out)
        if (const std::string file = platform::normalize(platform::join(dir, name)); !write_if_changed(file, text)) errors.push_back("cannot write " + file);
    // files an earlier run wrote that this one did not; every other file stays
    for (const std::string& f : earlier)
        if (std::find(written.begin(), written.end(), f) == written.end()) (void)platform::remove_file(platform::join(dir, f));
    for (const std::string& e : errors) std::printf("%s\n", e.c_str());
    if (!errors.empty()) return 1;
    std::printf("%zu guides, %zu API pages, %zu chapters, the home page, the search and the indexes in %s\n", counts[0], counts[1], counts[2], dir.c_str());
    return 0;
}

bool read_guides(std::string_view folder, std::vector<Guide>& out, std::string& error) {
    const std::string file = platform::join(folder, kLearnIndex);
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(file, text) || !core::json::parse(text, v, perr) || v.type() != Type::Object) {
        error = "cannot read " + file + ": jage manual html writes it";
        return false;
    }
    const Value* format = v.find("format");
    const Value* guides = v.find("guides");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-learn" || guides == nullptr || guides->type() != Type::Array) {
        error = file + " is no learn index of format jage-learn";
        return false;
    }
    const auto text_of = [](const Value& g, const char* key) {
        const Value* m = g.find(key);
        return m != nullptr && m->type() == Type::String ? m->as_string() : std::string();
    };
    for (const Value& g : guides->as_array()) {
        Guide guide{text_of(g, "id"), text_of(g, "title"), text_of(g, "summary"), text_of(g, "category"), text_of(g, "level"), text_of(g, "page"), 0};
        const Value* m = g.find("minutes");
        guide.minutes = m != nullptr && m->type() == Type::Int ? m->as_int() : 0;
        if (guide.title.empty() || !guide.page.starts_with("guide-") || !guide.page.ends_with(".html") || guide.page.find_first_of("/\\") != std::string::npos) {
            error = file + " holds a guide without its title and a page of the form guide-NN-name.html";
            return false;
        }
        out.push_back(std::move(guide));
    }
    return true;
}

}  // namespace jage::editor::manual_site
