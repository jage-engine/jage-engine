// The manual from the editor: help.manual, the Help menu's chapters and jage manual list (manual 14, "The manual from the editor").
#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/third_party.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

bool manual_html(const std::string& source, const std::string& out, jage::platform::ProcessResult& result, int exit_code = 0) {
    const std::vector<std::string_view> args{"manual", "html", "--source", source, "--out", out};
    return jage::test::run_process(JAGE_CLI_BINARY, args, result, exit_code);
}

bool portal(const std::string& docs, const std::string& out, jage::platform::ProcessResult& result, int exit_code = 0) {
    const std::string manual = p::join(docs, "manual"), guides = p::join(docs, "guides"), api = p::join(docs, "api");
    const std::vector<std::string_view> args{"manual", "html", "--source", manual, "--guides", guides, "--api", api, "--out", out};
    return jage::test::run_process(JAGE_CLI_BINARY, args, result, exit_code);
}

bool copy_markdown(const std::string& from, const std::string& to) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(from, entries) || !p::create_directories(to)) return false;
    for (const p::FileInfo& e : entries) {
        std::string text;
        if (e.directory) {
            if (!copy_markdown(p::join(from, e.name), p::join(to, e.name))) return false;
        } else if ((e.name.ends_with(".md") || e.name.ends_with(".png")) && (!p::read_text(p::join(from, e.name), text) || !p::write_text(p::join(to, e.name), text))) {
            return false;
        }
    }
    return true;
}

std::string attribute_at(const std::string& html, std::size_t at) {
    const std::size_t end = html.find('"', at);
    return end == std::string::npos ? std::string() : html.substr(at, end - at);
}
}  // namespace

JAGE_TEST(help, help_manual_returns_an_existing_page_and_opens_nothing_in_a_batch_run) {
    p::set_batch_mode(true);
    JAGE_CHECK(!ed::manual_pages_folder().empty());
    ed::Session s;
    const ed::CommandResult index = s.run("help.manual");
    if (!index.ok) std::printf("    %s\n", index.error.c_str());
    JAGE_CHECK(index.ok && index.value.find("opened")->as_bool() == false);
    JAGE_CHECK(index.ok && index.value.find("page")->as_string().ends_with("/index.html") && p::exists(index.value.find("page")->as_string()));
    for (const ed::HelpEntry& e : ed::help_menu_entries()) {
        const ed::CommandResult r = s.run("help.manual", e.guide.empty() ? j::Value(j::Object{{"chapter", j::Value(e.chapter)}}) : j::Value(j::Object{{"guide", j::Value(e.guide)}}));
        JAGE_CHECK(r.ok && p::exists(r.value.find("page")->as_string()) && !r.value.find("opened")->as_bool());
    }
    // Your first game opens the Quickstart guide, not the maintainer chapter
    JAGE_CHECK(ed::help_menu_entries()[0].title == "Your first game" && ed::help_menu_entries()[0].guide == "01-quickstart");
    const ed::CommandResult guide = s.run("help.manual", j::Value(j::Object{{"guide", j::Value("01-quickstart")}}));
    JAGE_CHECK(guide.ok && guide.value.find("page")->as_string().ends_with("/guide-01-quickstart.html"));
    const ed::CommandResult no_guide = s.run("help.manual", j::Value(j::Object{{"guide", j::Value("99-none")}}));
    JAGE_CHECK(!no_guide.ok && no_guide.error == "the manual has no guide 99-none: jage manual list names them");
    const ed::CommandResult both = s.run("help.manual", j::Value(j::Object{{"guide", j::Value("01-quickstart")}, {"chapter", j::Value(39)}}));
    JAGE_CHECK(!both.ok && both.error == "help.manual takes chapter or guide, not both");
    const ed::CommandResult first = s.run("help.manual", j::Value(j::Object{{"chapter", j::Value(39)}}));
    JAGE_CHECK(first.ok && first.value.find("page")->as_string().ends_with("/39-first-game.html"));
    const ed::CommandResult none = s.run("help.manual", j::Value(j::Object{{"chapter", j::Value(98)}}));
    JAGE_CHECK(!none.ok && none.error == "the manual has no chapter 98: jage manual list names them");
    const ed::CommandResult zero = s.run("help.manual", j::Value(j::Object{{"chapter", j::Value(0)}}));
    JAGE_CHECK(!zero.ok && zero.error == "chapter: a whole number from 1 to 99");
}

// Help > Show Logs: the running editor's log and the one before it, which holds a crashed start; an MCP caller gets the paths and no window.
JAGE_TEST(help, help_logs_names_this_starts_log_and_the_one_before_and_says_when_none_is_there) {
    const jage::test::TempDir dir("help-logs", false);
    const std::string logs = p::join(dir.path(), "logs"), current = p::join(logs, "editor.log"), before = p::join(logs, "editor-prev.log");
    p::set_batch_mode(true);
    JAGE_CHECK(p::create_directories(logs));
    { ed::Session crashed; JAGE_CHECK(crashed.open_editor_log(logs)); }
    ed::Session s;
    JAGE_CHECK(s.open_editor_log(logs) && p::exists(current) && p::exists(before));
    const ed::CommandResult r = s.run("help.logs");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("folder")->as_string() == logs && r.value.find("file")->as_string() == current && r.value.find("previous")->as_string() == before);
    JAGE_CHECK(r.ok && !r.value.find("opened")->as_bool());
    p::set_batch_mode(false);
    {
        const jage::core::McpCallScope caller;
        const ed::CommandResult named = s.run("help.logs");
        JAGE_CHECK(named.ok && named.value.find("file")->as_string() == current && !named.value.find("opened")->as_bool());
    }
    p::set_batch_mode(true);
    // without a session's log the command names the editor's own folder below the user data
    std::string root;
    const bool had_root = p::get_env("JAGE_USER_DATA_DIR", root);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", p::join(dir.path(), "user")));
    ed::Session fresh;
    JAGE_CHECK(ed::editor_log_folder().starts_with(dir.path()));
    const ed::CommandResult none = fresh.run("help.logs");
    JAGE_CHECK(!none.ok && none.error == "the editor has written no log yet: " + p::join(ed::editor_log_folder(), "editor.log") + " is not there");
    JAGE_CHECK(ed::editor_log_folder().starts_with(dir.path()) && p::create_directories(ed::editor_log_folder()) && p::write_text(p::join(ed::editor_log_folder(), "editor.log"), ""));
    const ed::CommandResult own = fresh.run("help.logs");
    JAGE_CHECK(own.ok && own.value.find("folder")->as_string() == ed::editor_log_folder() && own.value.find("previous") == nullptr);
    JAGE_CHECK(had_root ? p::set_env("JAGE_USER_DATA_DIR", root) : p::unset_env("JAGE_USER_DATA_DIR"));
}

JAGE_TEST(help, help_licences_names_the_file_with_the_text_jage_notices_prints) {
    p::set_batch_mode(true);
    ed::Session s;
    const ed::CommandResult r = s.run("help.licences");
    std::string text;
    JAGE_CHECK(r.ok && !r.value.find("opened")->as_bool() && p::read_text(r.value.find("page")->as_string(), text) && text == jage::core::third_party_notices());
    const auto rows = ed::menu_rows();
    JAGE_CHECK(std::ranges::any_of(rows, [](const ed::MenuRow& m) { return m.menu == "Help" && m.command == "help.licences"; }));
}

JAGE_TEST(help, jage_manual_list_names_every_chapter_with_its_page) {
    p::ProcessResult out;
    const std::vector<std::string_view> args{"manual", "list", "--json"};
    j::Value list;
    j::ParseError perr;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, out) && j::parse(out.stdout_text, list, perr));
    const j::Value* chapters = list.find("chapters");
    JAGE_CHECK(chapters != nullptr && chapters->type() == j::Type::Array && chapters->as_array().size() > 40);
    if (chapters == nullptr || chapters->type() != j::Type::Array) return;
    const std::string folder = ed::manual_pages_folder();
    JAGE_CHECK(p::exists(list.find("index")->as_string()));
    std::size_t sources = 0;
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(p::join(JAGE_REPO_ROOT, "docs/manual"), entries));
    for (const p::FileInfo& e : entries)
        if (!e.directory && e.name.ends_with(".md") && e.name != "00-index.md") ++sources;
    JAGE_CHECK(chapters->as_array().size() == sources);
    for (const j::Value& c : chapters->as_array()) {
        const std::string file = c.find("file")->as_string();
        if (!p::exists(file)) std::printf("    chapter %lld: %s is missing\n", static_cast<long long>(c.find("number")->as_int()), file.c_str());
        JAGE_CHECK(p::exists(file) && !c.find("title")->as_string().empty());
    }
    // the guides of docs/guides, each with its page, for launchers
    const j::Value* guides = list.find("guides");
    JAGE_CHECK(guides != nullptr && guides->type() == j::Type::Array);
    if (guides == nullptr || guides->type() != j::Type::Array) return;
    entries.clear();
    JAGE_CHECK(p::list_directory(p::join(JAGE_REPO_ROOT, "docs/guides"), entries));
    std::size_t guide_sources = 0;
    for (const p::FileInfo& e : entries) guide_sources += !e.directory && e.name.ends_with(".md") ? 1 : 0;
    JAGE_CHECK(guides->as_array().size() == guide_sources && guide_sources >= 6);
    for (const j::Value& g : guides->as_array()) JAGE_CHECK(p::exists(g.find("file")->as_string()) && g.find("file")->as_string().starts_with(folder) && g.find("minutes")->as_int() > 0);
}

// Bug: jage manual html removed every HTML file in --out that it had not just written.
JAGE_TEST(help, manual_html_removes_only_pages_it_wrote_and_refuses_a_link_to_a_missing_chapter) {
    const jage::test::TempDir root("manual-html");
    const std::string source = p::join(root.path(), "src"), out = p::join(root.path(), "out");
    JAGE_CHECK(p::create_directories(source) && p::create_directories(out));
    JAGE_CHECK(p::write_text(p::join(source, "01-one.md"), "# 01 - One\n\nSee [two](02-two.md).\n") && p::write_text(p::join(source, "02-two.md"), "# 02 - Two\n\nText.\n"));
    JAGE_CHECK(p::write_text(p::join(out, "notes.html"), "<p>mine</p>\n"));
    p::ProcessResult r;
    JAGE_CHECK(manual_html(source, out, r));
    JAGE_CHECK(p::exists(p::join(out, "01-one.html")) && p::exists(p::join(out, "02-two.html")) && p::exists(p::join(out, "index.html")) && p::exists(p::join(out, "manual/02-two.md")));
    JAGE_CHECK(p::exists(p::join(out, "notes.html")));
    // a chapter that left the source loses its page; the foreign file stays
    JAGE_CHECK(p::remove_file(p::join(source, "02-two.md")) && p::write_text(p::join(source, "01-one.md"), "# 01 - One\n\nText.\n"));
    JAGE_CHECK(manual_html(source, out, r));
    JAGE_CHECK(!p::exists(p::join(out, "02-two.html")) && !p::exists(p::join(out, "manual/02-two.md")) && p::exists(p::join(out, "01-one.html")) && p::exists(p::join(out, "notes.html")));
    JAGE_CHECK(p::write_text(p::join(source, "01-one.md"), "# 01 - One\n\nSee [nothing](99-nothing.md).\n"));
    JAGE_CHECK(manual_html(source, out, r, 1));
    JAGE_CHECK(r.stdout_text.find("01-one.md:3: a link to 99-nothing.md, a chapter the folder does not hold") != std::string::npos);
}

// The portal of the public pages calls its chapters a manual; without --public they are the engine reference.
JAGE_TEST(help, the_portal_of_the_public_pages_titles_its_chapters_manual) {
    const jage::test::TempDir root("portal-public");
    const std::string source = p::join(root.path(), "src"), out = p::join(root.path(), "out"), own = p::join(root.path(), "own");
    JAGE_CHECK(p::create_directories(source) && p::write_text(p::join(source, "00-index.md"), "# Test manual\n\n- [One](01-one.md)\n"));
    JAGE_CHECK(p::write_text(p::join(source, "01-one.md"), "# 01 - One\n\nText.\n"));
    p::ProcessResult r;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"manual", "html", "--source", source, "--public", "--out", out}, r) && manual_html(source, own, r));
    std::size_t old_title = 0;
    for (const char* file : {"index.html", "reference.html", "01-one.html", "learn-index.json", "search-index.js", "llms.txt"}) {
        std::string text, reference;
        JAGE_CHECK(p::read_text(p::join(out, file), text) && text.find("Manual") != std::string::npos && text.find("Engine reference") == std::string::npos);
        JAGE_CHECK(p::read_text(p::join(own, file), reference));
        old_title += reference.find("Engine reference") != std::string::npos ? 1 : 0;
    }
    JAGE_CHECK(old_title == 6);
}

// The pages' stylesheet takes its colours from the editor's :root tokens.
JAGE_TEST(help, the_manual_stylesheet_uses_only_colours_of_the_editor_theme) {
    std::string css, uss;
    JAGE_CHECK(p::read_text(p::join(ed::manual_pages_folder(), "manual.css"), css) && p::read_text(p::join(JAGE_REPO_ROOT, "engine/editor/theme/editor.uss"), uss));
    const std::size_t root = uss.find(":root"), end = uss.find('}', root);
    JAGE_CHECK(root != std::string::npos && end != std::string::npos);
    if (root == std::string::npos || end == std::string::npos) return;
    const std::string tokens = uss.substr(root, end - root);
    // the dark theme is the editor's; the light theme after its media query has colours of its own
    const std::size_t light = css.find("@media (prefers-color-scheme: light)");
    JAGE_CHECK(light != std::string::npos && css.find(":root[data-theme=light]", light) != std::string::npos);
    css = css.substr(0, light);
    std::size_t colours = 0;
    for (std::size_t at = css.find('#'); at != std::string::npos; at = css.find('#', at + 1)) {
        const std::string colour = css.substr(at, 7);
        if (tokens.find(colour) == std::string::npos) std::printf("    manual.css: %s is no colour of editor.uss's :root\n", colour.c_str());
        JAGE_CHECK(tokens.find(colour) != std::string::npos);
        ++colours;
    }
    JAGE_CHECK(colours > 0);
}

// The portal from the repository's docs written from two copies of its sources: the same bytes, no path of either copy, every link and anchor reaches a page and a heading, and its two indexes name only what the pages hold.
JAGE_TEST(help, the_portal_is_deterministic_and_every_link_and_anchor_resolves) {
    const jage::test::TempDir root("portal");
    const std::string a = p::join(root.path(), "a"), b = p::join(root.path(), "copy-b"), out_a = p::join(root.path(), "out-a"), out_b = p::join(root.path(), "out-b");
    for (const char* folder : {"manual", "guides", "api"})
        JAGE_CHECK(copy_markdown(p::join(JAGE_REPO_ROOT, std::string("docs/") + folder), p::join(a, folder)) && copy_markdown(p::join(JAGE_REPO_ROOT, std::string("docs/") + folder), p::join(b, folder)));
    p::ProcessResult r;
    JAGE_CHECK(portal(a, out_a, r));
    std::printf("%s", r.stdout_text.find("cannot") != std::string::npos || r.stdout_text.find(": a ") != std::string::npos ? r.stdout_text.c_str() : "");
    JAGE_CHECK(portal(b, out_b, r));
    std::vector<std::string> rel_a, rel_b;
    auto walk = [](const std::string& base, std::vector<std::string>& out) {
        std::vector<std::string> queue{""};
        while (!queue.empty()) {
            const std::string sub = std::move(queue.back());
            queue.pop_back();
            std::vector<p::FileInfo> entries;
            if (!p::list_directory(sub.empty() ? base : p::join(base, sub), entries)) return false;
            for (const p::FileInfo& e : entries) {
                const std::string rel = sub.empty() ? e.name : sub + "/" + e.name;
                if (e.directory) queue.push_back(rel);
                else out.push_back(rel);
            }
        }
        return true;
    };
    JAGE_CHECK(walk(out_a, rel_a) && walk(out_b, rel_b));
    std::sort(rel_a.begin(), rel_a.end());
    std::sort(rel_b.begin(), rel_b.end());
    JAGE_CHECK(rel_a == rel_b && rel_a.size() > 50);
    std::map<std::string, std::string> pages;
    for (const std::string& rel : rel_a) {
        std::string one, two;
        JAGE_CHECK(p::read_text(p::join(out_a, rel), one) && p::read_text(p::join(out_b, rel), two));
        if (one != two) std::printf("    %s differs between the two runs\n", rel.c_str());
        JAGE_CHECK(one == two);
        JAGE_CHECK(one.find(root.path()) == std::string::npos && one.find(JAGE_REPO_ROOT) == std::string::npos);
        // nothing from the network: no font, stylesheet, script or image
        JAGE_CHECK(one.find("src=\"http") == std::string::npos && one.find("stylesheet\" href=\"http") == std::string::npos);
        if (rel == "manual.css" || rel == "site.js") JAGE_CHECK(one.find("http") == std::string::npos && one.find("url(") == std::string::npos && one.find("@import") == std::string::npos);
        if (rel.ends_with(".html")) pages[rel] = std::move(one);
    }
    const auto has_anchor = [&](const std::string& page, const std::string& id) { return pages.count(page) != 0 && pages[page].find("id=\"" + id + "\"") != std::string::npos; };
    std::size_t checked = 0, pictures = 0;
    for (const auto& [name, html] : pages) {
        for (const std::string_view attr : {"href=\"", "src=\""}) {
            for (std::size_t at = html.find(attr); at != std::string::npos; at = html.find(attr, at + 1)) {
                const std::string target = attribute_at(html, at + attr.size());
                if (target.starts_with("https://") || target.starts_with("mailto:")) continue;
                const std::size_t hash = target.find('#');
                const std::string file = target.substr(0, hash), page = file.empty() ? name : file;
                const bool there = p::exists(p::join(out_a, page)) && (hash == std::string::npos || has_anchor(page, target.substr(hash + 1)));
                if (!there) std::printf("    %s: %s does not resolve\n", name.c_str(), target.c_str());
                const bool picture = file.starts_with("guides/pictures/") && file.ends_with(".png");
                JAGE_CHECK(there && (picture || file.find('/') == std::string::npos));
                if (picture && attr == "src=\"") ++pictures;
                ++checked;
            }
        }
    }
    JAGE_CHECK(checked > 5000 && pictures >= 20);
    std::string text;
    j::Value learn, chapters;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(out_a, "learn-index.json"), text) && j::parse(text, learn, perr) && learn.find("format")->as_string() == "jage-learn");
    JAGE_CHECK(p::read_text(p::join(out_a, "chapters.json"), text) && j::parse(text, chapters, perr));
    JAGE_CHECK(learn.find("chapters")->as_array().size() == chapters.find("chapters")->as_array().size() && pages.count(learn.find("home")->as_string()) == 1 && pages.count(learn.find("reference")->as_string()) == 1);
    std::set<std::string> categories;
    for (const j::Value& g : learn.find("guides")->as_array()) {
        const std::string level = g.find("level")->as_string(), category = g.find("category")->as_string();
        categories.insert(category);
        JAGE_CHECK(!g.find("title")->as_string().empty() && !g.find("summary")->as_string().empty() && g.find("minutes")->as_int() > 0 && pages.count(g.find("page")->as_string()) == 1);
        JAGE_CHECK((level == "beginner" || level == "intermediate" || level == "advanced") && (category == "getting-started" || category == "user-guide"));
        JAGE_CHECK(!g.find("steps")->as_array().empty());
    }
    JAGE_CHECK(learn.find("guides")->as_array().size() >= 6 && categories.size() == 2);
    for (const j::Value& api : learn.find("api")->as_array()) JAGE_CHECK(pages.count(api.find("page")->as_string()) == 1);
    // the search: a script that file:// pages load, one row per page title and heading, each reaching its page and anchor
    const std::string prefix = "window.JAGE_SEARCH = ";
    j::Value search;
    JAGE_CHECK(p::read_text(p::join(out_a, "search-index.js"), text) && text.starts_with(prefix) && text.ends_with(";\n"));
    JAGE_CHECK(j::parse(text.substr(prefix.size(), text.size() - prefix.size() - 2), search, perr) && search.type() == j::Type::Array && search.as_array().size() > 1000);
    std::size_t titles = 0;
    for (const j::Value& row : search.as_array()) {
        JAGE_CHECK(row.type() == j::Type::Array && row.as_array().size() == 5);
        const std::string page = row.as_array()[1].as_string(), anchor = row.as_array()[3].as_string();
        JAGE_CHECK(pages.count(page) == 1 && (anchor.empty() || has_anchor(page, anchor)));
        if (anchor.empty()) ++titles;
    }
    JAGE_CHECK(titles == pages.size());
}

// A guide without its front matter, a link to an anchor its page does not hold and one to a guide that is not there each stop the portal with their line.
JAGE_TEST(help, the_portal_has_a_csharp_api_page_from_the_xml_documentation) {
    const jage::test::TempDir root("portal-csharp");
    const std::string docs = root.path(), out = p::join(root.path(), "out"), xml = p::join(root.path(), "Game.xml"), manual = p::join(docs, "manual");
    JAGE_CHECK(p::create_directories(manual) && p::write_text(p::join(manual, "01-one.md"), "# 01 - One\n\nText.\n"));
    JAGE_CHECK(p::write_text(xml, "<?xml version=\"1.0\"?>\n<doc>\n<assembly>\n<name>Game.Runtime</name>\n</assembly>\n<members>\n"
                                  "<member name=\"T:Game.Motion.Mover\">\n<summary>Moves an <see cref=\"T:Game.Entity\"/> when a &lt; b &amp; <c>x</c>.</summary>\n</member>\n"
                                  "<member name=\"M:Game.Motion.Mover.Push(System.Single,System.Collections.Generic.List{Game.Entity})\">\n<summary>pushes by\n   <paramref name=\"force\"/></summary>\n"
                                  "<param name=\"force\">newtons</param>\n<returns><see langword=\"true\"/> when it moved</returns>\n</member>\n"
                                  "<member name=\"M:Game.Motion.Mover.#ctor(System.Int32)\">\n<summary>a mover</summary>\n</member>\n"
                                  "<member name=\"T:Game.Motion.Mover.Mode\">\n<summary>how it moves</summary>\n</member>\n"
                                  "<member name=\"F:Game.Motion.Mover.Mode.Glide\">\n<summary>glides</summary>\n</member>\n"
                                  "<member name=\"P:Game.Entity.Id\">\n<summary>the id</summary>\n</member>\n</members>\n</doc>\n"));
    const std::vector<std::string_view> args{"manual", "html", "--source", manual, "--csharp", xml, "--out", out};
    p::ProcessResult r;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r, 0));
    std::string page, search, learn, chapter;
    JAGE_CHECK(p::read_text(p::join(out, "api-csharp.html"), page) && p::read_text(p::join(out, "search-index.js"), search) && p::read_text(p::join(out, "learn-index.json"), learn));
    JAGE_CHECK(page.find("<h2 id=\"ns-game\">Game</h2>\n<h3 id=\"t-game-entity\">Entity</h3>") != std::string::npos);
    JAGE_CHECK(page.find("<h2 id=\"ns-game-motion\">Game.Motion</h2>\n<h3 id=\"t-game-motion-mover\">Mover</h3>") != std::string::npos);
    JAGE_CHECK(page.find("<p>Moves an <code>Entity</code> when a &lt; b &amp; <code>x</code>.</p>") != std::string::npos);
    JAGE_CHECK(page.find("<dt><code>Push(float, List&lt;Entity&gt;)</code><span class=\"api-kind\">method</span></dt>\n<dd>pushes by <code>force</code><ul class=\"api-params\"><li><code>force</code> newtons</li></ul>"
                         "<p class=\"api-returns\">Returns <code>true</code> when it moved</p></dd>") != std::string::npos);
    JAGE_CHECK(page.find("<dt><code>Mover(int)</code><span class=\"api-kind\">constructor</span></dt>") != std::string::npos);
    JAGE_CHECK(page.find("<h3 id=\"t-game-motion-mover-mode\">Mover.Mode</h3>") != std::string::npos && page.find("<code>Glide</code><span class=\"api-kind\">field</span>") != std::string::npos);
    JAGE_CHECK(search.find("\"Mover.Mode\"") != std::string::npos && search.find("\"t-game-motion-mover-mode\"") != std::string::npos);
    JAGE_CHECK(learn.find("\"api-csharp.html\"") != std::string::npos && p::read_text(p::join(out, "01-one.html"), chapter) && chapter.find("<a href=\"api-csharp.html\"><span>C# API</span>") != std::string::npos);
    JAGE_CHECK(p::write_text(xml, "<doc></doc>\n"));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r, 1) && r.stdout_text.find("Game.xml: not the XML documentation of an assembly") != std::string::npos);
}

JAGE_TEST(help, the_portal_refuses_a_guide_without_front_matter_and_a_dead_anchor) {
    const jage::test::TempDir root("portal-refuse");
    const std::string docs = root.path(), out = p::join(root.path(), "out");
    JAGE_CHECK(p::create_directories(p::join(docs, "manual")) && p::create_directories(p::join(docs, "guides")) && p::create_directories(p::join(docs, "api")));
    JAGE_CHECK(p::write_text(p::join(docs, "manual/01-one.md"), "# 01 - One\n\n## Usage\n\nText.\n"));
    const std::string front = "---\ntitle: First\nsummary: S.\ncategory: getting-started\nlevel: beginner\nminutes: 5\n---\n# First\n\n";
    JAGE_CHECK(p::write_text(p::join(docs, "guides/01-first.md"), front + "## Step 1: Go\n\nSee [usage](../manual/01-one.md#usage) and [none](../manual/01-one.md#nothing).\n"));
    JAGE_CHECK(p::write_text(p::join(docs, "guides/02-second.md"), "# Second\n\nText.\n"));
    p::ProcessResult r;
    JAGE_CHECK(portal(docs, out, r, 1));
    JAGE_CHECK(r.stdout_text.find("01-first.md:12: a link to ../manual/01-one.md#nothing, an anchor that page does not hold") != std::string::npos);
    JAGE_CHECK(r.stdout_text.find("02-second.md:1: a guide starts with its front matter") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(docs, "guides/02-second.md"), front + "## Step 1: Go\n\nSee [x](03-third.md) and [y](#step-1-go).\n"));
    JAGE_CHECK(p::write_text(p::join(docs, "guides/01-first.md"), front + "## Step 1: Go\n\nSee [usage](../manual/01-one.md#usage).\n"));
    JAGE_CHECK(portal(docs, out, r, 1));
    JAGE_CHECK(r.stdout_text.find("02-second.md:12: a link to 03-third.md, a guide the folder does not hold") != std::string::npos && r.stdout_text.find("#step-1-go") == std::string::npos);
    JAGE_CHECK(p::write_text(p::join(docs, "guides/02-second.md"), front + "## Step 1: Go\n\nSee [y](#step-1-go).\n"));
    JAGE_CHECK(portal(docs, out, r));
    std::string page;
    JAGE_CHECK(p::read_text(p::join(out, "guide-01-first.html"), page) && page.find("<section class=\"step\">\n<h2 id=\"step-1-go\">") != std::string::npos);
    JAGE_CHECK(page.find("<a href=\"01-one.html#usage\">") != std::string::npos && page.find("aria-current=\"page\"><span>First</span>") != std::string::npos);
}

JAGE_TEST(help, the_portal_writes_llms_txt_and_llms_full_txt_with_resolving_links) {
    const jage::test::TempDir root("portal-llms");
    const std::string a = p::join(root.path(), "a"), b = p::join(root.path(), "copy-b");
    const std::string out_a = p::join(root.path(), "out-a"), out_b = p::join(root.path(), "out-b");
    for (const char* folder : {"manual", "guides", "api"})
        JAGE_CHECK(copy_markdown(p::join(JAGE_REPO_ROOT, std::string("docs/") + folder), p::join(a, folder)) && copy_markdown(p::join(JAGE_REPO_ROOT, std::string("docs/") + folder), p::join(b, folder)));
    const std::string xml_a = p::join(a, "Sample.xml"), xml_b = p::join(b, "Sample.xml");
    const std::string xml = "<?xml version=\"1.0\"?>\n<doc>\n<assembly>\n<name>Sample.Runtime</name>\n</assembly>\n<members>\n"
                            "<member name=\"T:Sample.Mover\"><summary>Moves entities.</summary></member>\n<member name=\"T:Sample.Row`1\"><summary>One row.</summary></member>\n"
                            "<member name=\"M:Sample.Mover.Step(System.Single)\"><summary>Advances by <paramref name=\"dt\"/>.</summary><param name=\"dt\">seconds</param></member>\n"
                            "</members>\n</doc>\n";
    JAGE_CHECK(p::write_text(xml_a, xml) && p::write_text(xml_b, xml));
    auto run_portal = [](const std::string& docs, const std::string& csharp_xml, const std::string& out, p::ProcessResult& res) {
        const std::string manual = p::join(docs, "manual"), guides = p::join(docs, "guides"), api = p::join(docs, "api");
        const std::vector<std::string_view> args{"manual", "html", "--source", manual, "--guides", guides, "--api", api, "--csharp", csharp_xml, "--out", out};
        return jage::test::run_process(JAGE_CLI_BINARY, args, res, 0);
    };
    p::ProcessResult r;
    JAGE_CHECK(run_portal(a, xml_a, out_a, r) && run_portal(b, xml_b, out_b, r));
    std::string llms_a, llms_b, full_a, full_b, index_html, learn_text;
    JAGE_CHECK(p::read_text(p::join(out_a, "llms.txt"), llms_a) && p::read_text(p::join(out_b, "llms.txt"), llms_b));
    JAGE_CHECK(p::read_text(p::join(out_a, "llms-full.txt"), full_a) && p::read_text(p::join(out_b, "llms-full.txt"), full_b));
    JAGE_CHECK(llms_a == llms_b && full_a == full_b && !llms_a.empty() && !full_a.empty());
    JAGE_CHECK(llms_a.find(root.path()) == std::string::npos && full_a.find(root.path()) == std::string::npos);
    const std::string h1 = "# " + std::string(jage::core::kProductName) + " " + std::string(jage::core::version_name()) + "\n";
    JAGE_CHECK(llms_a.starts_with(h1) && full_a.starts_with(h1));
    for (const char* sec : {"\n## Getting started\n", "\n## User guide\n", "\n## API reference\n", "\n## Engine reference\n"})
        JAGE_CHECK(llms_a.find(sec) != std::string::npos);
    // learn-index.json names both files and index.html links them in its footer
    j::Value learn;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(out_a, "learn-index.json"), learn_text) && j::parse(learn_text, learn, perr));
    const j::Value* llms_v = learn.find("llms");
    const j::Value* full_v = learn.find("llms_full");
    JAGE_CHECK(llms_v != nullptr && llms_v->type() == j::Type::String && llms_v->as_string() == "llms.txt");
    JAGE_CHECK(full_v != nullptr && full_v->type() == j::Type::String && full_v->as_string() == "llms-full.txt");
    JAGE_CHECK(p::read_text(p::join(out_a, "index.html"), index_html));
    JAGE_CHECK(index_html.find("<footer") != std::string::npos && index_html.find("href=\"llms.txt\"") != std::string::npos && index_html.find("href=\"llms-full.txt\"") != std::string::npos);
    // every portal page has exactly one bullet in llms.txt, every link resolves in --out, and llms-full.txt has each page's first heading once
    const std::size_t expected_pages = learn.find("guides")->as_array().size() + learn.find("api")->as_array().size() + 1u + learn.find("chapters")->as_array().size();
    std::set<std::string> linked_paths;
    std::size_t bullet_count = 0;
    for (std::size_t at = 0; at < llms_a.size();) {
        const std::size_t end = std::min(llms_a.find('\n', at), llms_a.size());
        const std::string_view line(llms_a.data() + at, end - at);
        at = end + 1;
        if (!line.starts_with("- [")) continue;
        ++bullet_count;
        const std::size_t mid = line.find("]("), close = mid == std::string_view::npos ? mid : line.find(')', mid + 2);
        JAGE_CHECK(mid != std::string_view::npos && close != std::string_view::npos);
        if (close == std::string_view::npos) continue;
        const std::string rel(line.substr(mid + 2, close - mid - 2));
        JAGE_CHECK(!rel.empty() && rel[0] != '/' && rel.find("..") == std::string::npos);
        JAGE_CHECK(p::exists(p::join(out_a, rel)));
        JAGE_CHECK(linked_paths.insert(rel).second);
        JAGE_CHECK(line.size() > close + 3 && line.substr(close + 1, 2) == ": ");
    }
    JAGE_CHECK(bullet_count == expected_pages && linked_paths.count("api/csharp.md") == 1 && linked_paths.count("manual/00-index.md") == 1);
    JAGE_CHECK(full_a.find("\n---\ntitle:") == std::string::npos);
    for (const std::string& rel : linked_paths) {
        std::string md;
        JAGE_CHECK(p::read_text(p::join(out_a, rel), md));
        std::string heading;
        bool in_fm = false;
        for (std::size_t at = 0, n = 0; at < md.size(); ++n) {
            const std::size_t end = std::min(md.find('\n', at), md.size());
            std::string_view l(md.data() + at, end - at);
            if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
            at = end + 1;
            if (n == 0 && l == "---") { in_fm = true; continue; }
            if (in_fm) { if (l == "---") in_fm = false; continue; }
            if (l.starts_with("# ")) { heading = std::string(l); break; }
        }
        JAGE_CHECK(!heading.empty());
        const std::string needle = "\n" + heading + "\n";
        std::size_t hits = 0;
        for (std::size_t pos = full_a.find(needle); pos != std::string::npos; pos = full_a.find(needle, pos + 1)) ++hits;
        if (hits != 1) std::printf("    %s: heading \"%s\" occurred %zu times in llms-full.txt\n", rel.c_str(), heading.c_str(), hits);
        JAGE_CHECK(hits == 1);
        JAGE_CHECK(full_a.find("Path: `" + rel + "`") != std::string::npos);
    }
    // --markdown: the pages' Markdown is in a folder of the installed engine already, so the portal holds no copy and llms.txt lies beside those files
    const std::string beside = p::join(a, "portal"), manual = p::join(a, "manual"), guides = p::join(a, "guides"), api = p::join(a, "api");
    const std::vector<std::string_view> args{"manual", "html", "--source", manual, "--guides", guides, "--api", api, "--csharp", xml_a, "--markdown", "..", "--out", beside};
    std::string llms_beside;
    // twice: the second run finds the C# page of the first among the API pages
    for (int run = 0; run < 2; ++run) JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r, 0) && p::read_text(p::join(a, "llms.txt"), llms_beside) && llms_beside == llms_a);
    std::string csharp;
    JAGE_CHECK(p::read_text(p::join(a, "api/csharp.md"), csharp) && csharp.find("\n``Sample.Row`1`` in Sample.Runtime\n") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(beside, "manual")) && !p::exists(p::join(beside, "guides")) && !p::exists(p::join(beside, "llms.txt")) && p::exists(p::join(a, "llms-full.txt")));
    JAGE_CHECK(p::read_text(p::join(beside, "index.html"), index_html) && index_html.find("href=\"../llms.txt\"") != std::string::npos);
    // the build tree's own portal is made that way: both files in share/jage/docs, where an install puts the Markdown
    const std::string built = ed::manual_pages_folder();
    std::string built_llms;
    JAGE_CHECK(!built.empty() && p::read_text(p::normalize(p::join(built, "../../llms.txt")), built_llms) && p::exists(p::normalize(p::join(built, "../../llms-full.txt"))) && !p::exists(p::join(built, "llms.txt")));
    JAGE_CHECK(built_llms.starts_with(h1));
}
