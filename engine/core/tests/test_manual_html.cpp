// core::markdown_to_html: the manual's Markdown subset as static pages (manual 02, "Manual pages").
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/markdown.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::core;
namespace p = jage::platform;

std::string text_of(const std::string& file) {
    std::string text;
    (void)p::read_text(file, text);
    return text;
}

// what a reader sees of inline Markdown: escapes, backticks and stars gone, a link's text kept
std::string visible_markdown(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\' && i + 1 < s.size() && std::ispunct(static_cast<unsigned char>(s[i + 1])) != 0) {
            out += s[++i];
            continue;
        }
        if (c == '`') {
            std::size_t n = 0;
            while (i + n < s.size() && s[i + n] == '`') ++n;
            const std::size_t end = s.find(std::string(n, '`'), i + n);
            if (end == std::string_view::npos) {
                out += s.substr(i);
                break;
            }
            std::string_view code = s.substr(i + n, end - i - n);
            if (code.size() >= 2 && code.front() == ' ' && code.back() == ' ') code = code.substr(1, code.size() - 2);
            out += code;
            i = end + n - 1;
            continue;
        }
        if (c == '*') continue;
        if (c == '[') {
            const std::size_t mid = s.find("](", i), close = mid == std::string_view::npos ? mid : s.find(')', mid);
            if (close != std::string_view::npos) {
                out += visible_markdown(s.substr(i + 1, mid - i - 1));
                i = close;
                continue;
            }
        }
        out += c;
    }
    return out;
}

// the text of each <hN> of a page, its tags left out and its entities read
std::vector<std::string> page_headings(const std::string& html) {
    std::vector<std::string> out;
    for (std::size_t at = html.find("<h"); at != std::string::npos; at = html.find("<h", at + 1)) {
        if (at + 3 >= html.size() || std::isdigit(static_cast<unsigned char>(html[at + 2])) == 0) continue;
        const std::size_t open_end = html.find('>', at), close = html.find("</h" + std::string(1, html[at + 2]) + ">", at);
        if (open_end == std::string::npos || close == std::string::npos) break;
        std::string text;
        bool in_tag = false;
        for (std::size_t k = open_end + 1; k < close; ++k) {
            if (html[k] == '<') in_tag = true;
            else if (html[k] == '>') in_tag = false;
            else if (!in_tag) text += html[k];
        }
        for (const auto& [entity, c] : {std::pair<std::string_view, char>{"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&amp;", '&'}})
            for (std::size_t e = text.find(entity); e != std::string::npos; e = text.find(entity, e + 1)) text.replace(e, entity.size(), 1, c);
        out.push_back(std::move(text));
    }
    return out;
}

// the text of each # heading of a chapter outside its fences, without the closing run of # that follows a space
std::vector<std::string> source_headings(std::string_view md) {
    std::vector<std::string> out;
    bool fenced = false;
    for (std::size_t start = 0; start < md.size();) {
        std::size_t end = md.find('\n', start);
        if (end == std::string_view::npos) end = md.size();
        std::string_view line = md.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t lead = line.find_first_not_of(' ');
        if (lead == std::string_view::npos) continue;
        if (line.substr(lead).starts_with("```")) {
            fenced = !fenced;
            continue;
        }
        if (fenced || lead > 3 || line[lead] != '#') continue;
        std::size_t level = 0;
        while (lead + level < line.size() && line[lead + level] == '#') ++level;
        if (level > 6 || (lead + level < line.size() && line[lead + level] != ' ')) continue;
        std::string_view text = line.substr(std::min(line.size(), lead + level));
        while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
        const std::size_t hashes = text.find_last_not_of('#');
        if (hashes != std::string_view::npos && hashes + 1 < text.size() && text[hashes] == ' ') text = text.substr(0, hashes);
        while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
        while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
        out.push_back(visible_markdown(text));
    }
    return out;
}
// the generated reference a guide is checked against: CLI rows, editor command rows and palette titles
struct CliReference {
    std::map<std::string, std::string, std::less<>> commands, editor;
    std::set<std::string, std::less<>> titles;
};

std::vector<std::string_view> lines_of(std::string_view text) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = text.substr(at, end - at);
        if (line.ends_with('\r')) line.remove_suffix(1);
        out.push_back(line);
        at = end + 1;
    }
    return out;
}

CliReference cli_reference(const std::string& api) {
    CliReference r;
    const std::string cli = text_of(p::join(api, "cli.md")), python = text_of(p::join(api, "python.md")), pyi = text_of(p::join(api, "jage.pyi"));
    for (const std::string_view line : lines_of(cli))
        if (const std::size_t end = line.find('`', 3); line.starts_with("| `") && end != std::string_view::npos) r.commands.emplace(line.substr(3, end - 3), line);
    for (const std::string_view line : lines_of(python)) {
        const std::size_t cell = line.find("` | `");
        const std::size_t end = cell == std::string_view::npos ? cell : line.find('`', cell + 5);
        if (!line.starts_with("| `") || end == std::string_view::npos) continue;
        const std::string_view name = line.substr(cell + 5, end - cell - 5);
        if (name.find('.') != std::string_view::npos && name.find(' ') == std::string_view::npos) r.editor.emplace(name, line);
    }
    for (const std::string_view line : lines_of(pyi)) {
        const std::size_t quote = line.find('"'), colon = line.find(": ");
        if (line.find("(editor command ") != std::string_view::npos && quote < colon && colon != std::string_view::npos) r.titles.emplace(line.substr(quote + 1, colon - quote - 1));
    }
    return r;
}

// a guide as the portal converts it: without its carriage returns and with its front matter blanked, so that lines keep their numbers
std::string guide_body(std::string text) {
    std::erase(text, '\r');
    const std::size_t end = text.starts_with("---\n") ? text.find("\n---\n", 3) : std::string::npos;
    for (std::size_t i = 0; end != std::string::npos && i < end + 4; ++i)
        if (text[i] != '\n') text[i] = ' ';
    return text;
}

// a picture a guide names that is not there or says nothing about itself, and a file under pictures/ that no guide names
std::vector<std::string> picture_findings(const std::string& guides, std::size_t& named) {
    std::set<std::string> held, used;
    std::vector<p::FileInfo> folders, files;
    if (p::list_directory(p::join(guides, "pictures"), folders))
        for (const p::FileInfo& folder : folders) {
            if (!folder.directory) held.insert("pictures/" + folder.name);
            else if (p::list_directory(p::join(guides, "pictures/" + folder.name), files))
                for (const p::FileInfo& f : files) held.insert("pictures/" + folder.name + "/" + f.name);
        }
    std::vector<std::string> out;
    JAGE_CHECK(p::list_directory(guides, files));
    for (const p::FileInfo& f : files) {
        if (f.directory || !f.name.ends_with(".md")) continue;
        c::MarkdownBody body;
        c::MarkdownError error;
        const c::MarkdownPageOf page_of = [](std::string_view) { return std::string("page.html"); };
        const c::MarkdownPictureOf picture_of = [&](std::string_view file) {
            used.emplace(file);
            return held.count(std::string(file)) != 0 ? c::MarkdownPicture{std::string(file), 1, 1} : c::MarkdownPicture{};
        };
        if (!c::markdown_to_body(guide_body(text_of(p::join(guides, f.name))), page_of, body, error, picture_of)) out.push_back(f.name + ":" + std::to_string(error.line) + ": " + error.what);
    }
    // a guide that cannot be read names nothing, and all its pictures would seem unnamed
    const bool read = out.empty();
    for (const std::string& file : held)
        if (read && used.count(file) == 0) out.push_back(file + ": no guide names this picture");
    named = used.size();
    return out;
}

// every `jage` command, --option, editor command and key= a guide names, and every palette title it quotes, against the reference
std::vector<std::string> guide_findings(std::string_view name, std::string_view text, const CliReference& ref, std::size_t& checked) {
    std::vector<std::string> out;
    auto commands = ref.editor;
    std::string example;
    bool fence = false, csharp = false;
    std::size_t number = 0;
    for (const std::string_view line : lines_of(text)) {
        ++number;
        const std::string where = std::string(name) + ":" + std::to_string(number) + ": ";
        if (line.starts_with("```")) {
            fence = !fence;
            csharp = fence && line == "```csharp";
            example.clear();
            continue;
        }
        if (csharp) {
            constexpr std::string_view mark = "[EditorCommand(\"";
            const auto start = line.find(mark);
            if (start != std::string_view::npos) {
                const auto first = start + mark.size();
                if (const auto end = line.find('"', first); end != std::string_view::npos) example = line.substr(first, end - first);
            } else if (!example.empty() && line.contains("(EditorContext ")) {
                std::string params;
                for (auto at = line.find(','); at < line.find(')'); at = line.find(',', at + 1)) {
                    const auto end = line.find_first_of(",)", at + 1);
                    const auto space = line.rfind(' ', end);
                    if (space > at && space < end) params += "`" + std::string(line.substr(space + 1, end - space - 1)) + "`";
                }
                commands.emplace(example, params);
                example.clear();
            }
            continue;
        }
        std::vector<std::string_view> codes;
        if (fence) codes.push_back(line);
        else
            for (std::size_t at = line.find('`'); at != std::string_view::npos;) {
                const std::size_t end = line.find('`', at + 1);
                if (end == std::string_view::npos) break;
                codes.push_back(line.substr(at + 1, end - at - 1));
                at = line.find('`', end + 1);
            }
        for (const std::string_view code : codes) {
            if (!code.starts_with("jage ")) continue;
            std::vector<std::string_view> words;
            for (std::size_t at = 0; at < code.size();) {
                const std::size_t end = std::min(code.find(' ', at), code.size());
                if (end > at) words.push_back(code.substr(at, end - at));
                at = end + 1;
            }
            if (words.size() < 2) continue;
            ++checked;
            const auto command = ref.commands.find(words[1]);
            if (command == ref.commands.end()) {
                out.push_back(where + "jage " + std::string(words[1]) + " is no command of the CLI (docs/api/cli.md)");
                continue;
            }
            for (std::size_t i = 2; i < words.size(); ++i) {
                const std::string_view option = words[i].substr(0, words[i].find('='));
                if (option.starts_with("--") && command->second.find(option) == std::string::npos) out.push_back(where + "jage " + std::string(words[1]) + " has no option " + std::string(option));
            }
            if (words[1] != "edit" || words.size() < 3) continue;
            if (words[2] == "list" && command->second.contains("| list ")) continue;
            const auto editor = commands.find(words[2]);
            if (editor == commands.end()) {
                out.push_back(where + std::string(words[2]) + " is no editor command (docs/api/python.md)");
                continue;
            }
            for (std::size_t i = 3; i < words.size(); ++i) {
                const std::size_t eq = words[i].find('=');
                if (eq == std::string_view::npos || words[i].starts_with("-")) continue;
                if (editor->second.find("`" + std::string(words[i].substr(0, eq)) + "`") == std::string::npos) out.push_back(where + std::string(words[2]) + " has no parameter " + std::string(words[i].substr(0, eq)));
            }
        }
        if (fence || (line.find("Cmd+K") == std::string_view::npos && line.find("Ctrl+K") == std::string_view::npos && line.find("alette") == std::string_view::npos)) continue;
        for (const std::string_view lead : {std::string_view("type `"), std::string_view("command `")}) {
            for (std::size_t at = line.find(lead); at != std::string_view::npos; at = line.find(lead, at + 1)) {
                if (at > 0 && line[at - 1] != ' ') continue;
                const std::size_t begin = at + lead.size(), end = line.find('`', begin);
                if (end == std::string_view::npos) break;
                const std::string_view title = line.substr(begin, end - begin);
                if (title.starts_with("jage")) continue;
                ++checked;
                if (ref.titles.count(title) == 0) out.push_back(where + std::string(title) + " is no editor command title (docs/api/jage.pyi)");
            }
        }
    }
    return out;
}

// A chapter's body as the portal makes it: a link to a guide beside the manual becomes the guide's page.
bool chapter_body(const std::string& text, std::string& html, c::MarkdownError& error) {
    c::MarkdownBody body;
    const auto page_of = [](std::string_view file) {
        const bool guide = file.starts_with("../guides/");
        const std::string page = c::chapter_page_name(guide ? file.substr(10) : file);
        return guide && !page.empty() ? "guide-" + page : page;
    };
    const bool ok = c::markdown_to_body(text, page_of, body, error);
    html = std::move(body.html);
    return ok;
}

}  // namespace

JAGE_TEST(manual_html, a_chapter_with_every_construct_of_the_subset_gives_the_expected_page) {
    const std::string fixture = std::string(JAGE_MARKDOWN_FIXTURE) + "/constructs.md", expected = std::string(JAGE_MARKDOWN_FIXTURE) + "/constructs.html";
    std::string html;
    c::MarkdownError error;
    const bool ok = c::markdown_to_html(text_of(fixture), "99 - Fixture chapter", html, error);
    if (!ok) std::printf("    %s:%zu: %s\n", fixture.c_str(), error.line, error.what.c_str());
    JAGE_CHECK(ok);
    const std::string want = text_of(expected);
    if (html != want) std::printf("    the page differs from %s; it reads:\n%s", expected.c_str(), html.c_str());
    JAGE_CHECK(html == want);
}

JAGE_TEST(manual_html, every_chapter_of_the_manual_converts) {
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(JAGE_MANUAL_DIR, entries));
    std::size_t chapters = 0;
    for (const p::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".md")) continue;
        JAGE_CHECK(!c::chapter_page_name(e.name).empty());
        const std::string file = p::join(JAGE_MANUAL_DIR, e.name);
        std::string html;
        c::MarkdownError error;
        const bool ok = chapter_body(text_of(file), html, error);
        if (!ok) std::printf("    %s:%zu: %s\n", file.c_str(), error.line, error.what.c_str());
        JAGE_CHECK(ok);
        ++chapters;
    }
    JAGE_CHECK(chapters > 40);
}

// Bug: "## C#" lost its # in seven chapters; every heading of the manual keeps its text and punctuation on its page.
JAGE_TEST(manual_html, every_heading_of_the_manual_keeps_its_text) {
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(JAGE_MANUAL_DIR, entries));
    std::size_t headings = 0;
    for (const p::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".md")) continue;
        const std::string text = text_of(p::join(JAGE_MANUAL_DIR, e.name));
        std::string html;
        c::MarkdownError error;
        JAGE_CHECK(chapter_body(text, html, error));
        std::vector<std::string> shown = page_headings(html);
        for (const std::string& want : source_headings(text)) {
            const auto it = std::find(shown.begin(), shown.end(), want);
            if (it == shown.end()) std::printf("    %s: the heading \"%s\" is not on its page as written\n", e.name.c_str(), want.c_str());
            JAGE_CHECK(it != shown.end());
            if (it != shown.end()) shown.erase(it);
            ++headings;
        }
    }
    JAGE_CHECK(headings > 400);
}

// Each construct outside the subset is refused with the line it stands on.
JAGE_TEST(manual_html, a_construct_outside_the_subset_is_refused_with_its_line) {
    struct Case {
        const char* markdown;
        std::size_t line;
        const char* what;
    };
    const Case cases[] = {
        {"text\n\n![a picture](picture.png)\n", 3, "an image"},
        {"text\n```sh\njage version\n", 2, "a fenced code block without its closing fence"},
        {"one\ntwo `open\n", 2, "a code span without its closing backticks"},
        {"| a | b |\n|---|---|\n| 1 |\n", 3, "a table row of 1 cells under a header of 2"},
        {"| a | b |\n| 1 | 2 |\n", 1, "a table row without the separator row under its header"},
        {"text\n\n---\n", 3, "a horizontal rule"},
        {"Title\n===\n", 2, "a heading underlined with ===: the manual writes # headings"},
        {"text\n\n    indented\n", 3, "an indented code block: the manual fences its code with ```"},
        {"see [the reference](../api/cli.md)\n", 1, "a link to ../api/cli.md, which is no chapter of the manual and no web address"},
        {"- item\n\n  ![a picture](p.png)\n", 3, "an image"},
        {"text with _emphasis_\n", 1, "emphasis with _: the manual writes *em* and **strong**"},
        {"one\n__strong__\n", 2, "emphasis with _: the manual writes *em* and **strong**"},
        {"~~gone~~\n", 1, "strikethrough with ~~"},
        {"[x](14-editor.md \"title\")\n", 1, "a link with a title or a space in its target: the manual writes [text](target)"},
        {"[x][ref]\n\n[ref]: https://example.com\n", 3, "a link reference definition: the manual writes [text](target)"},
        {"a line<br>\n", 1, "raw HTML: the manual writes Markdown"},
        {"<span class=\"x\">y</span>\n", 1, "raw HTML: the manual writes Markdown"},
        {"a&nbsp;b\n", 1, "an HTML entity (&nbsp;): the manual writes the character itself"},
        {"a | b\n---|---\n1 | 2\n", 1, "a table row that does not start with |: the manual's tables start every row with |"},
        {"see [Rust](https://en.wikipedia.org/wiki/Rust_(fungus))\n", 1, "a link target with parentheses: write them as %28 and %29"},
    };
    for (const Case& k : cases) {
        std::string html;
        c::MarkdownError error;
        const bool ok = c::markdown_to_html(k.markdown, "t", html, error);
        if (ok || error.line != k.line || error.what != k.what) std::printf("    %s gives line %zu: %s\n", k.markdown, error.line, error.what.c_str());
        JAGE_CHECK(!ok && error.line == k.line && error.what == k.what);
    }
    JAGE_CHECK(c::chapter_page_name("14-editor.md") == "14-editor.html" && c::chapter_page_name("00-index.md") == "index.html");
    for (const char* no : {"README.md", "14-Editor.md", "1-editor.md", "14-editor.txt", "14-.md", "../14-editor.md"}) JAGE_CHECK(c::chapter_page_name(no).empty());
    // nesting refused before it runs out of stack, on the line it stands on
    for (const std::string& deep : {"text\n\n" + std::string(50000, '>') + " a\n", "text\n\n" + [] {
                                        std::string s;
                                        for (int k = 0; k < 10000; ++k) s += "> - ";
                                        return s + "a\n";
                                    }()}) {
        std::string html;
        c::MarkdownError error;
        const bool ok = c::markdown_to_html(deep, "t", html, error);
        JAGE_CHECK(!ok && error.line == 3 && error.what == "nesting deeper than 32 levels of quotes and lists");
    }
}

// A page's body for the portal: callouts, its headings with their ids, and its links with their pages and anchors through the caller's resolver.
JAGE_TEST(manual_html, a_body_names_its_headings_links_and_callouts) {
    const std::string md = "# Title\n\n## Step 1: Open `the` *Tool*\n\n> [!TIP]\n> Press `Cmd+N`.\n\n> [!WARNING]\n> Save first.\n\n> plain\n\nSee [a](../manual/14-editor.md#the-tour), [b](02-two.md) and [c](#title).\n";
    c::MarkdownBody body;
    c::MarkdownError error;
    const c::MarkdownPageOf page_of = [](std::string_view f) { return f == "02-two.md" ? std::string("guide-02-two.html") : f == "../manual/14-editor.md" ? std::string("14-editor.html") : std::string(); };
    JAGE_CHECK(c::markdown_to_body(md, page_of, body, error));
    JAGE_CHECK(body.headings.size() == 2 && body.headings[1].level == 2 && body.headings[1].id == "step-1-open-the-tool" && body.headings[1].text == "Step 1: Open the Tool");
    JAGE_CHECK(body.html.find("<blockquote class=\"callout callout-tip\">\n<p class=\"callout-title\">Tip</p>\n<p>Press <code>Cmd+N</code>.</p>") != std::string::npos);
    JAGE_CHECK(body.html.find("<blockquote class=\"callout callout-warning\">") != std::string::npos && body.html.find("<blockquote>\n<p>plain</p>") != std::string::npos);
    JAGE_CHECK(body.html.find("<a href=\"14-editor.html#the-tour\">a</a>") != std::string::npos && body.html.find("<a href=\"guide-02-two.html\">b</a>") != std::string::npos);
    JAGE_CHECK(body.links.size() == 3 && body.links[0].page == "14-editor.html" && body.links[0].anchor == "the-tour" && body.links[0].line == 13);
    JAGE_CHECK(body.links[1].file == "02-two.md" && body.links[1].anchor.empty() && body.links[2].file.empty() && body.links[2].anchor == "title");
    JAGE_CHECK(!c::markdown_to_body("[x](03-three.md)\n", page_of, body, error) && error.line == 1 && error.what == "a link to 03-three.md, which is no chapter of the manual and no web address");
}

JAGE_TEST(manual_html, every_command_option_and_palette_title_a_guide_names_is_in_the_generated_reference) {
    const std::string guides = p::join(JAGE_MANUAL_DIR, "../guides");
    const CliReference ref = cli_reference(p::join(JAGE_MANUAL_DIR, "../api"));
    JAGE_CHECK(ref.commands.count("build") == 1 && ref.editor.count("shadergraph.material") == 1 && ref.titles.count("Add Rigid Body") == 1);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(guides, files));
    std::size_t checked = 0, read = 0;
    for (const p::FileInfo& f : files) {
        if (!f.name.ends_with(".md")) continue;
        ++read;
        for (const std::string& finding : guide_findings(f.name, text_of(p::join(guides, f.name)), ref, checked)) {
            std::printf("    %s\n", finding.c_str());
            JAGE_CHECK(false);
        }
    }
    JAGE_CHECK(read >= 6 && checked >= 20);
    std::size_t planted = 0;
    const std::vector<std::string> found = guide_findings("x.md",
                                                          "Run `jage bild .` and `jage build . --plattform mac`.\n```sh\njage edit shadergraph.material --project . pth=a\njage edit shadergraph.nope\n```\n"
                                                          "Press `Cmd+K`, type `Add Rigid Bodies` and press `Enter`. The command `Drop to Rest` in the palette settles them.\n",
                                                          ref, planted);
    for (const std::string& finding : found) std::printf("    planted: %s\n", finding.c_str());
    JAGE_CHECK(planted == 6 && found.size() == 5);
    JAGE_CHECK(found.size() == 5 && found[0] == "x.md:1: jage bild is no command of the CLI (docs/api/cli.md)" && found[1] == "x.md:1: jage build has no option --plattform");
    JAGE_CHECK(found.size() == 5 && found[2] == "x.md:3: shadergraph.material has no parameter pth" && found[3] == "x.md:4: shadergraph.nope is no editor command (docs/api/python.md)");
    JAGE_CHECK(found.size() == 5 && found[4] == "x.md:6: Add Rigid Bodies is no editor command title (docs/api/jage.pyi)");
    const auto examples = guide_findings("garden.md", "```csharp\n[EditorCommand(\"garden.pick\", \"Pick\")]\npublic static void Pick(EditorContext c, string id) {}\n```\n"
                                                      "```sh\njage edit list --project .\njage edit garden.pick id=a\njage edit garden.pick di=a\njage edit garden.pik\n```\n",
                                         ref, planted);
    JAGE_CHECK(examples.size() == 2 && examples[0].contains("no parameter di") && examples[1].contains("garden.pik is no editor command"));
}

// A picture is part of the subset only where the caller names pictures: it links to itself and stands at the size the caller gives.
JAGE_TEST(manual_html, a_picture_of_a_body_shows_its_text_and_size_and_links_to_itself) {
    c::MarkdownBody body;
    c::MarkdownError error;
    const c::MarkdownPageOf page_of = [](std::string_view) { return std::string(); };
    const c::MarkdownPictureOf picture_of = [](std::string_view f) { return f == "pictures/01/a.png" ? c::MarkdownPicture{"../guides/" + std::string(f), 320, 200} : c::MarkdownPicture{}; };
    JAGE_CHECK(c::markdown_to_body("# T\n\n![The \"Cube\" row\nin the list](pictures/01/a.png)\n", page_of, body, error, picture_of));
    JAGE_CHECK(body.html.find("<a class=\"picture\" href=\"../guides/pictures/01/a.png\"><img src=\"../guides/pictures/01/a.png\" alt=\"The &quot;Cube&quot; row in the list\" width=\"320\" height=\"200\" loading=\"lazy\"></a>") != std::string::npos);
    JAGE_CHECK(body.images.size() == 1 && body.images[0].line == 3 && body.images[0].file == "pictures/01/a.png" && body.images[0].alt == "The \"Cube\" row in the list");
    struct Case {
        const char* markdown;
        const char* what;
    };
    for (const Case& k : {Case{"![ ](pictures/01/a.png)\n", "a picture without alternative text"}, Case{"![x](pictures/01/b.png)\n", "a picture pictures/01/b.png, which is not there"},
                          Case{"![x] (pictures/01/a.png)\n", "a picture that is not written ![text](file)"}, Case{"[![x](pictures/01/a.png)](https://example.com)\n", "an image"}}) {
        const bool ok = c::markdown_to_body(k.markdown, page_of, body, error, picture_of);
        if (ok || error.what != k.what) std::printf("    %s gives: %s\n", k.markdown, error.what.c_str());
        JAGE_CHECK(!ok && error.line == 1 && error.what == k.what);
    }
}

JAGE_TEST(manual_html, every_picture_a_guide_names_is_there_with_its_text_and_no_picture_lies_unnamed) {
    std::size_t named = 0;
    for (const std::string& finding : picture_findings(p::join(JAGE_MANUAL_DIR, "../guides"), named)) {
        std::printf("    %s\n", finding.c_str());
        JAGE_CHECK(false);
    }
    JAGE_CHECK(named >= 20);
    // each of the three faults in a folder of its own
    const auto planted = [](std::string_view tag, std::string_view guide) {
        const jage::test::TempDir dir(tag);
        JAGE_CHECK(p::create_directories(dir.child("pictures/01")));
        JAGE_CHECK(p::write_text(dir.child("pictures/01/a.png"), "a") && p::write_text(dir.child("x.md"), guide));
        std::size_t count = 0;
        const std::vector<std::string> found = picture_findings(dir.path(), count);
        for (const std::string& finding : found) std::printf("    planted: %s\n", finding.c_str());
        return found;
    };
    const std::vector<std::string> missing = planted("missing", "![A](pictures/01/a.png)\n![B](pictures/01/b.png)\n");
    JAGE_CHECK(missing.size() == 1 && missing[0] == "x.md:2: a picture pictures/01/b.png, which is not there");
    const std::vector<std::string> silent = planted("silent", "![](pictures/01/a.png)\n");
    JAGE_CHECK(silent.size() == 1 && silent[0] == "x.md:1: a picture without alternative text");
    const std::vector<std::string> unnamed = planted("unnamed", "Text.\n");
    JAGE_CHECK(unnamed.size() == 1 && unnamed[0] == "pictures/01/a.png: no guide names this picture");
}

JAGE_TEST(manual_html, llms_txt_and_llms_full_txt_cover_every_page_resolve_and_repeat_identically) {
    JAGE_CHECK(c::first_markdown_sentence("# Title\n\n`engine/core` (`jage/core/version.hpp`) is the foundation. Next sentence.\n") == "`engine/core` (`jage/core/version.hpp`) is the foundation.");
    JAGE_CHECK(c::first_markdown_sentence("# UI controls\n\n| Type | Leaf |\n|---|---|\n| Label | yes |\n").empty());
    JAGE_CHECK(c::strip_markdown_front_matter("---\ntitle: One\nsummary: S.\n---\n\n# One\n\nBody.\n") == "# One\n\nBody.\n");
    const std::string docs_root = p::join(JAGE_MANUAL_DIR, "..");
    auto collect_pages = [&]() {
        std::vector<c::LlmsPage> out;
        std::vector<p::FileInfo> guide_files, api_files, manual_files;
        JAGE_CHECK(p::list_directory(p::join(docs_root, "guides"), guide_files));
        JAGE_CHECK(p::list_directory(p::join(docs_root, "api"), api_files));
        JAGE_CHECK(p::list_directory(JAGE_MANUAL_DIR, manual_files));
        std::vector<c::LlmsPage> guides_start, guides_user;
        for (const p::FileInfo& e : guide_files) {
            if (e.directory || !e.name.ends_with(".md")) continue;
            const std::string md = text_of(p::join(p::join(docs_root, "guides"), e.name));
            std::string title, summary, category;
            for (const std::string_view l : lines_of(md)) {
                if (l == "---" && !title.empty()) break;
                if (l.starts_with("title:")) title = std::string(l.substr(6));
                else if (l.starts_with("summary:")) summary = std::string(l.substr(8));
                else if (l.starts_with("category:")) category = std::string(l.substr(9));
            }
            auto trim_lead = [](std::string& s) {
                while (!s.empty() && s.front() == ' ') s.erase(s.begin());
            };
            trim_lead(title);
            trim_lead(summary);
            trim_lead(category);
            c::LlmsPage pg{category, title, "guides/" + e.name, summary, c::strip_markdown_front_matter(md)};
            if (category == "getting-started") guides_start.push_back(std::move(pg));
            else guides_user.push_back(std::move(pg));
        }
        for (c::LlmsPage& pg : guides_start) out.push_back(std::move(pg));
        for (c::LlmsPage& pg : guides_user) out.push_back(std::move(pg));
        for (const p::FileInfo& e : api_files) {
            if (e.directory || !e.name.ends_with(".md")) continue;
            const std::string md = text_of(p::join(p::join(docs_root, "api"), e.name));
            std::string title = e.name.substr(0, e.name.size() - 3);
            for (const std::string_view l : lines_of(md)) {
                if (l.starts_with("# ")) { title = std::string(l.substr(2)); break; }
            }
            out.push_back(c::LlmsPage{"api", title, "api/" + e.name, {}, c::strip_markdown_front_matter(md)});
        }
        std::vector<c::LlmsPage> chapters;
        for (const p::FileInfo& e : manual_files) {
            if (e.directory || !e.name.ends_with(".md")) continue;
            const std::string md = text_of(p::join(JAGE_MANUAL_DIR, e.name));
            std::string title = e.name == "00-index.md" ? std::string("Engine reference") : e.name;
            if (e.name != "00-index.md") {
                for (const std::string_view l : lines_of(md)) {
                    if (l.starts_with("# ")) { title = std::string(l.substr(2)); break; }
                }
            }
            c::LlmsPage pg{"reference", title, "manual/" + e.name, {}, c::strip_markdown_front_matter(md)};
            if (e.name == "00-index.md") out.push_back(std::move(pg));
            else chapters.push_back(std::move(pg));
        }
        for (c::LlmsPage& pg : chapters) out.push_back(std::move(pg));
        return out;
    };
    const std::vector<c::LlmsPage> pages_a = collect_pages(), pages_b = collect_pages();
    JAGE_CHECK(pages_a.size() > 50 && pages_a.size() == pages_b.size());
    const std::string llms_a = c::build_llms_index(c::version_name(), pages_a);
    const std::string llms_b = c::build_llms_index(c::version_name(), pages_b);
    const std::string full_a = c::build_llms_full(c::version_name(), pages_a);
    const std::string full_b = c::build_llms_full(c::version_name(), pages_b);
    JAGE_CHECK(llms_a == llms_b && full_a == full_b);
    const std::string h1 = "# " + std::string(c::kProductName) + " " + std::string(c::version_name()) + "\n";
    JAGE_CHECK(llms_a.starts_with(h1) && full_a.starts_with(h1));
    for (const char* sec : {"\n## Getting started\n", "\n## User guide\n", "\n## API reference\n", "\n## Engine reference\n"})
        JAGE_CHECK(llms_a.find(sec) != std::string::npos);
    std::set<std::string> seen;
    std::size_t bullets = 0;
    for (const std::string_view line : lines_of(llms_a)) {
        if (!line.starts_with("- [")) continue;
        ++bullets;
        const std::size_t mid = line.find("]("), close = mid == std::string_view::npos ? mid : line.find(')', mid + 2);
        JAGE_CHECK(mid != std::string_view::npos && close != std::string_view::npos);
        if (close == std::string_view::npos) continue;
        const std::string rel(line.substr(mid + 2, close - mid - 2));
        JAGE_CHECK(!rel.empty() && rel[0] != '/' && rel.find("..") == std::string::npos);
        JAGE_CHECK(p::exists(p::join(docs_root, rel)));
        JAGE_CHECK(seen.insert(rel).second);
        JAGE_CHECK(line.size() > close + 3 && line.substr(close + 1, 2) == ": ");
    }
    JAGE_CHECK(bullets == pages_a.size() && seen.size() == pages_a.size());
    JAGE_CHECK(full_a.find("\n---\ntitle:") == std::string::npos);
    for (const c::LlmsPage& pg : pages_a) {
        const std::size_t nl = pg.markdown.find('\n');
        const std::string heading = nl == std::string::npos ? pg.markdown : pg.markdown.substr(0, nl);
        JAGE_CHECK(heading.starts_with("# "));
        const std::string needle = "\n" + heading + "\n";
        std::size_t hits = 0;
        for (std::size_t pos = full_a.find(needle); pos != std::string::npos; pos = full_a.find(needle, pos + 1)) ++hits;
        if (hits != 1) std::printf("    %s: heading \"%s\" occurred %zu times in llms-full.txt\n", pg.path.c_str(), heading.c_str(), hits);
        JAGE_CHECK(hits == 1);
        JAGE_CHECK(full_a.find("Path: `" + pg.path + "`") != std::string::npos);
    }
}
