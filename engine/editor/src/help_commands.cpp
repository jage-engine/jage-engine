// The manual as static HTML pages: jage manual html and list, help.manual and the Help menu's chapters (manual 14, "The manual from the editor").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "manual_site.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/markdown.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kIndexFile = "chapters.json";
constexpr std::string_view kNoPages = "this engine has no manual pages (share/jage/docs/manual/html): its Markdown is in share/jage/docs/manual";
constexpr HelpEntry kHelpMenu[] = {{"Your first game", 0, "01-quickstart"}, {"Editor", 14, {}}, {"Build and platforms", 28, {}}};

struct Chapter {
    int number = 0;
    std::string title, page;
};

// a page `jage manual html` writes: index.html or the page of a chapter file
bool manual_page_name(std::string_view page) {
    if (page == "index.html") return true;
    return page.ends_with(".html") && core::chapter_page_name(std::string(page.substr(0, page.size() - 5)) + ".md") == page;
}

bool read_index(std::string_view folder, std::vector<Chapter>& out, std::string& error) {
    const std::string file = platform::join(folder, kIndexFile);
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(file, text) || !core::json::parse(text, v, perr) || v.type() != Type::Object) {
        error = "cannot read " + file + ": jage manual html writes it";
        return false;
    }
    const Value* format = v.find("format");
    const Value* chapters = v.find("chapters");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-manual" || chapters == nullptr || chapters->type() != Type::Array) {
        error = file + " is no chapter list of format jage-manual";
        return false;
    }
    for (const Value& c : chapters->as_array()) {
        const Value* n = c.find("number");
        const Value* t = c.find("title");
        const Value* p = c.find("page");
        if (n == nullptr || n->type() != Type::Int || t == nullptr || t->type() != Type::String || p == nullptr || p->type() != Type::String || !manual_page_name(p->as_string())) {
            error = file + " holds a chapter without its number, title and a page of the form NN-name.html";
            return false;
        }
        out.push_back(Chapter{static_cast<int>(n->as_int()), t->as_string(), p->as_string()});
    }
    return true;
}

int manual_list(bool json) {
    const std::string folder = manual_pages_folder();
    if (folder.empty()) {
        std::printf("%.*s\n", static_cast<int>(kNoPages.size()), kNoPages.data());
        return 1;
    }
    std::vector<Chapter> chapters;
    std::string error;
    if (!read_index(folder, chapters, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    std::vector<manual_site::Guide> guides;
    if (!manual_site::read_guides(folder, guides, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    const std::string index = platform::join(folder, "index.html");
    if (json) {
        Array list, guide_list;
        for (const Chapter& c : chapters) list.emplace_back(Value(Object{{"number", Value(c.number)}, {"title", Value(c.title)}, {"file", Value(platform::join(folder, c.page))}}));
        for (const manual_site::Guide& g : guides)
            guide_list.emplace_back(Value(Object{{"id", Value(g.id)}, {"title", Value(g.title)}, {"summary", Value(g.summary)}, {"category", Value(g.category)}, {"level", Value(g.level)},
                                                 {"minutes", Value(g.minutes)}, {"file", Value(platform::join(folder, g.page))}}));
        std::printf("%s\n", core::json::write(Value(Object{{"index", Value(index)}, {"guides", Value(std::move(guide_list))}, {"chapters", Value(std::move(list))}})).c_str());
        return 0;
    }
    std::printf("index %s\n", index.c_str());
    for (const manual_site::Guide& g : guides) std::printf("guide %s  %s\n", g.title.c_str(), platform::join(folder, g.page).c_str());
    for (const Chapter& c : chapters) std::printf("%02d %s  %s\n", c.number, c.title.c_str(), platform::join(folder, c.page).c_str());
    return 0;
}

int usage(std::string_view why) {
    std::printf("%.*s\n%s", static_cast<int>(why.size()), why.data(), core::usage_text(*core::find_command("manual")).c_str());
    return 2;
}

int cmd_manual(std::span<const std::string_view> args) {
    if (args.empty()) return usage("manual needs html or list");
    if (args[0] == "html") {
        manual_site::Sources sources;
        std::string out;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--source" && i + 1 < args.size()) sources.manual = std::string(args[++i]);
            else if (args[i] == "--guides" && i + 1 < args.size()) sources.guides = std::string(args[++i]);
            else if (args[i] == "--api" && i + 1 < args.size()) sources.api = std::string(args[++i]);
            else if (args[i] == "--csharp" && i + 1 < args.size()) sources.csharp.emplace_back(args[++i]);
            else if (args[i] == "--public") sources.public_pages = true;
            else if (args[i] == "--markdown" && i + 1 < args.size()) sources.markdown = std::string(args[++i]);
            else if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
            else return usage("unknown argument " + std::string(args[i]));
        }
        if (sources.manual.empty() || out.empty()) return usage("manual html needs --source <dir> and --out <dir>");
        if (platform::is_absolute(sources.markdown) || sources.markdown.find('\\') != std::string::npos) return usage("--markdown is a folder relative to --out, such as ../..");
        return manual_site::write(sources, out);
    }
    if (args[0] == "list") {
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") json = true;
            else return usage("unknown argument " + std::string(args[i]));
        }
        return manual_list(json);
    }
    return usage("unknown subcommand " + std::string(args[0]));
}

constexpr CommandParam kHelpManual[] = {{"chapter", "number", "the chapter's number from 1 to 99; the index when absent", false},
                                        {"guide", "string", "a game-creator guide's id as jage manual list names it (01-quickstart is the first game); instead of chapter", false},
                                        {"panel", "string", "a panel's id: the chapter or the package page its ? opens; instead of chapter and guide", false}};

constexpr CommandParam kNone[] = {{"", "", "", false}};

// The page a module's panel names: a file of a package the open project has.
CommandResult open_package_page(Session& s, std::string_view named) {
    const std::size_t slash = named.find('/');
    const std::string package(named.substr(0, slash)), file(slash == named.npos ? std::string_view() : named.substr(slash + 1));
    std::vector<assets::GamePackage> packages;
    std::string error, rel;
    if (s.project_folder().empty() || !assets::read_packages(s.project_folder(), packages, error))
        return CommandResult::fail("the page " + std::string(named) + " is in a package of a project" + (error.empty() ? ", and none is open" : ": " + error));
    const auto it = std::ranges::find(packages, package, &assets::GamePackage::name);
    if (it == packages.end()) return CommandResult::fail("the project has no package " + package + ", which holds the page " + file);
    if (!platform::fold_relative(file, rel, error)) return CommandResult::fail("the page " + std::string(named) + " is no path inside its package");
    const std::string page = platform::join(it->folder, rel);
    if (!platform::exists(page)) return CommandResult::fail(page + " is missing in the package " + package);
    const bool open = !platform::batch_mode();
    if (open && start_tool(s, ToolStart{"the system's default application", {}, ToolProgram::DefaultApp, {}, {page}}, error) == 0) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"page", Value(page)}, {"opened", Value(open)}}));
}

CommandResult help_manual(Session& s, const CommandArgs& a) {
    if (a.get("panel") != nullptr) {
        if (a.get("chapter") != nullptr || a.get("guide") != nullptr) return CommandResult::fail("help.manual takes chapter, guide or panel, one of them");
        const std::string panel = a.str("panel");
        if (const PanelEntry* entry = panel_registry.find(panel); entry != nullptr && !entry->page.empty()) return open_package_page(s, entry->page);
        const int chapter = panel_chapter(panel);
        if (chapter == 0) return CommandResult::fail("the panel " + panel + " names no manual page");
        return s.run("help.manual", Value(Object{{"chapter", Value(static_cast<std::int64_t>(chapter))}}));
    }
    const std::string folder = manual_pages_folder();
    if (folder.empty()) return CommandResult::fail(std::string(kNoPages));
    std::string page = platform::join(folder, "index.html"), error;
    if (a.get("guide") != nullptr) {
        if (a.get("chapter") != nullptr) return CommandResult::fail("help.manual takes chapter or guide, not both");
        const std::string id = a.str("guide");
        std::vector<manual_site::Guide> guides;
        if (!manual_site::read_guides(folder, guides, error)) return CommandResult::fail(error);
        const auto it = std::find_if(guides.begin(), guides.end(), [&](const manual_site::Guide& g) { return g.id == id; });
        if (it == guides.end()) return CommandResult::fail("the manual has no guide " + id + ": jage manual list names them");
        page = platform::join(folder, it->page);
    } else if (a.get("chapter") != nullptr) {
        std::uint64_t chapter = 0;
        if (!a.whole("chapter", 1, 1, 99, chapter, error)) return CommandResult::fail(error);
        std::vector<Chapter> chapters;
        if (!read_index(folder, chapters, error)) return CommandResult::fail(error);
        const auto it = std::find_if(chapters.begin(), chapters.end(), [&](const Chapter& c) { return c.number == static_cast<int>(chapter); });
        if (it == chapters.end()) return CommandResult::fail("the manual has no chapter " + std::to_string(chapter) + ": jage manual list names them");
        page = platform::join(folder, it->page);
    }
    if (!platform::exists(page)) return CommandResult::fail(page + " is missing: jage manual html writes the pages");
    const bool open = !platform::batch_mode();
    if (open && start_tool(s, ToolStart{"the system's browser", {}, ToolProgram::EnginePage, {page}, {}}, error) == 0)
        return CommandResult::fail("no program on this system opened " + page);
    return CommandResult::success(Value(Object{{"page", Value(page)}, {"opened", Value(open)}}));
}

// The logs lie outside every project, so the launcher shows them to a typed caller only; an MCP caller gets their paths.
CommandResult help_logs(Session& s, const CommandArgs&) {
    const std::string& open_log = s.console_log_file();
    const std::string folder = open_log.empty() ? editor_log_folder() : std::string(platform::parent_path(open_log));
    const std::string file = open_log.empty() ? platform::join(folder, "editor.log") : open_log, previous = platform::join(folder, "editor-prev.log");
    const std::string shown = platform::exists(file) ? file : previous;
    if (!platform::exists(shown)) return CommandResult::fail("the editor has written no log yet: " + file + " is not there");
    const bool open = !platform::batch_mode() && !mcp_call();
    std::string error;
    if (open && start_tool(s, ToolStart{std::string(platform::file_manager_name()), {}, ToolProgram::FileManager, {}, {shown}}, error) == 0) return CommandResult::fail(error);
    Object o;
    o.emplace_back("folder", Value(folder));
    if (platform::exists(file)) o.emplace_back("file", Value(file));
    if (platform::exists(previous)) o.emplace_back("previous", Value(previous));
    o.emplace_back("opened", Value(open));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult help_licences(Session& s, const CommandArgs&) {
    const std::string page = share_path("THIRD_PARTY_NOTICES.txt");
    if (page.empty()) return CommandResult::fail("this engine has no share/jage/THIRD_PARTY_NOTICES.txt: jage notices prints its text");
    const bool open = !platform::batch_mode();
    if (std::string error; open && start_tool(s, ToolStart{"the system's text viewer", {}, ToolProgram::EnginePage, {page}, {}}, error) == 0) return CommandResult::fail("no program on this system opened " + page);
    return CommandResult::success(Value(Object{{"page", Value(page)}, {"opened", Value(open)}}));
}

// The window shows it in its next frame; the answer holds the same text for a caller without one.
CommandResult help_about(Session& s, const CommandArgs&) {
    s.window_request = "about";
    s.touch("window");
    return CommandResult::success(Value(Object{{"name", Value(std::string(core::kProductName))}, {"version", Value(std::string(core::version_name()))}, {"text", Value(core::version_lines())}}));
}

}  // namespace

std::span<const HelpEntry> help_menu_entries() noexcept { return kHelpMenu; }

std::string manual_pages_folder() {
    const std::string folder = share_path("docs/manual/html");
    return !folder.empty() && platform::exists(platform::join(folder, kIndexFile)) ? folder : std::string();
}

}  // namespace jage::editor

JAGE_COMMAND("manual", "editor", "the documentation portal as static offline HTML pages: html converts the reference chapters of --source, the guides of --guides, the API pages of --api and the C# API of each --csharp XML documentation file into one site with a sidebar, search and an index for launchers, whose chapters --public titles Manual instead of Engine reference, with a copy of the Markdown or, with --markdown, links to the folder relative to --out that holds it; list names this engine's guides and chapters",
             "html --source <dir> [--guides <dir>] [--api <dir>] [--csharp <xml>]... [--public] [--markdown <dir>] --out <dir> | list [--json]", &jage::editor::cmd_manual, None,
             {.paths = "source guides api csharp markdown out", .flags = "public json"});
JAGE_EDITOR_COMMAND("help.about", "About JAGE Engine", "Help", "", "shows the engine's name, version and build with a button that copies them, the lines jage version prints; text in the answer holds them", jage::editor::kNone, &jage::editor::help_about, false, false, false, None);
JAGE_EDITOR_COMMAND("help.logs", "Show Logs", "Help", "", "shows the editor's log in the file manager and names its files: this start's log and the one of the start before, which has the end of an editor that crashed; under JAGE_BATCH=1 and for an MCP caller it only names them", {}, &jage::editor::help_logs, false, false, false, None);
JAGE_EDITOR_COMMAND("help.licences", "Third-Party Licences", "Help", "", "opens the licence texts of the software in this engine, the text jage notices prints; under JAGE_BATCH=1 it only returns the file", jage::editor::kNone, &jage::editor::help_licences, false, false, false, None);
JAGE_EDITOR_COMMAND("help.manual", "Manual", "Help", "", "opens the documentation's home, a chapter or a guide in the system's browser; under JAGE_BATCH=1 it only returns the page", jage::editor::kHelpManual, &jage::editor::help_manual, false, false, false, None);
