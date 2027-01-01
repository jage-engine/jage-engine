// A project's C# compiled with the engine's own SDK: the project files written where a project lacks them, a stamp over every input, one dotnet build (manual 39).
#include "compile_log.hpp"
#include "file_digests.hpp"
#include "jage/assets/packages.hpp"
#include "jage/scripting/project_xml.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <initializer_list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/scripting/component_sources.hpp"
#include "jage/core/code_files.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/host.hpp"
#include "jage/text/unicode.hpp"

namespace jage::scripting {
bool framework_enabled(const std::string& root) {
    std::string text;
    core::json::Value project;
    core::json::ParseError error;
    if (!platform::read_text(platform::join(root, "project.json"), text) || !core::json::parse(text, project, error)) return false;
    const auto* settings = project.find("settings");
    const auto* enabled = settings ? settings->find("framework") : nullptr;
    return enabled && enabled->type() == core::json::Type::Bool && enabled->as_bool();
}

namespace {

constexpr const char* kCodeFolder = "source";
constexpr const char* kTestsFolder = "tests";
constexpr const char* kEditorFolder = "editor";
constexpr const char* kDigestsFile = "digests.txt";  // the digests of what a check read, below cache/code
constexpr const char* kStampVersion = "jage-code-2";

// every file below a folder, as paths relative to it, without the folders a compiler or an IDE writes; false when a folder cannot be read to its end
bool list_inputs(const std::string& dir, const std::string& rel, std::vector<std::string>& out) {
    std::vector<platform::FileInfo> entries;
    bool whole = platform::list_if_there(dir, entries);
    for (const platform::FileInfo& e : entries) {
        if (e.name.starts_with(".") || e.name == "bin" || e.name == "obj") continue;
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        if (!e.directory) out.push_back(path);
        else if (!list_inputs(platform::join(dir, e.name), path, out)) whole = false;
    }
    return whole;
}

// a folder that cannot be read to its end counts as one with C#: the build then says what is wrong with it, and no game is made without its code
bool has_csharp(const std::string& dir) {
    std::vector<std::string> files;
    const bool whole = list_inputs(dir, "", files);
    return !whole || std::any_of(files.begin(), files.end(), [](const std::string& f) { return f.ends_with(".cs"); });
}

// the project's name in project.json as an assembly name, never its folder's, which a rename or another machine changes
std::string assembly_name(const std::string& project) {
    std::string name, text;
    core::json::Value v;
    core::json::ParseError perr;
    if (platform::read_text(platform::join(project, "project.json"), text) && core::json::parse(text, v, perr))
        if (const core::json::Value* n = v.find("name"); n != nullptr && n->type() == core::json::Type::String) name = n->as_string();
    return code_name(name);
}

// the one project file directly in a folder; empty when it has none, false when it has several
bool find_project_file(const std::string& dir, std::string& file, std::string& error) {
    file.clear();
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(dir, entries)) { error = "cannot read " + dir + " to its end"; return false; }
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".csproj")) continue;
        if (!file.empty()) { error = dir + " holds several project files (" + file + ", " + e.name + "): keep one"; return false; }
        file = e.name;
    }
    return true;
}

// <AssemblyName> of a project file, or the file's own name
std::string project_assembly(const std::string& csproj) {
    std::string text;
    if (platform::read_text(csproj, text)) {
        const std::size_t open = text.find("<AssemblyName>");
        const std::size_t close = open == std::string::npos ? open : text.find("</AssemblyName>", open);
        if (close != std::string::npos) return text.substr(open + 14, close - open - 14);
    }
    const std::string_view name = platform::file_name(csproj);
    return std::string(name.substr(0, name.size() - 7));
}

std::string stem(const std::string& csproj) { return csproj.substr(0, csproj.size() - 7); }

bool write_if_absent(const std::string& path, const std::string& text, std::string& error) {
    if (platform::exists(path)) return true;
    if (!platform::confinement_admits_write(path, error)) return false;
    if (!platform::write_text(path, text)) { error = "cannot write " + path; return false; }
    core::emit(core::Severity::Info, "scripting", "wrote " + path);
    return true;
}

bool write_if_changed(const std::string& path, const std::string& text, std::string& error) {
    std::string old;
    if (platform::read_text(path, old) && old == text) return true;
    if (!platform::write_text(path, text)) { error = "cannot write " + path; return false; }
    return true;
}

const char* const kProps =
    "<Project>\n"
    "  <!-- `jage script build` names the engine's C# SDK folder (JageCSharpDir); an IDE reads it from the file that command leaves in the cache. -->\n"
    "  <Import Project=\"$(MSBuildThisFileDirectory)cache/code/Jage.Engine.props\" Condition=\"'$(JageCSharpDir)' == '' and Exists('$(MSBuildThisFileDirectory)cache/code/Jage.Engine.props')\" />\n"
    "  <PropertyGroup>\n"
    "    <JageBuildRoot Condition=\"'$(JageBuildRoot)' == ''\">$(MSBuildThisFileDirectory)cache/code</JageBuildRoot>\n"
    "  </PropertyGroup>\n"
    "  <Import Project=\"$(JageCSharpDir)Directory.Build.props\" Condition=\"'$(JageCSharpDir)' != ''\" />\n"
    "</Project>\n";

std::string game_project_text(const std::string& name) {
    return "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
           "  <!-- The game's C#: every .cs file below this folder. `jage script build` compiles it (JAGE manual, chapter 39). -->\n"
           "  <PropertyGroup>\n"
           "    <AssemblyName>" + name + "</AssemblyName>\n"
           "    <RootNamespace>" + name + "</RootNamespace>\n"
           "    <IsAotCompatible>true</IsAotCompatible>\n"
           "  </PropertyGroup>\n"
           "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
           "</Project>\n";
}

std::string tests_project_text(const std::string& name, const std::string& game_csproj) {
    return "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
           "  <!-- The game's tests on Jage.Testing: `jage script test` compiles and runs them (JAGE manual, chapter 39). -->\n"
           "  <PropertyGroup>\n"
           "    <AssemblyName>" + name + ".Tests</AssemblyName>\n"
           "    <RootNamespace>" + name + ".Tests</RootNamespace>\n"
           "    <JageTesting>true</JageTesting>\n"
           "  </PropertyGroup>\n"
           "  <ItemGroup>\n"
           "    <ProjectReference Include=\"../" + std::string(kCodeFolder) + "/" + game_csproj + "\" />\n"
           "  </ItemGroup>\n"
           "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
           "</Project>\n";
}

std::string editor_project_text(const std::string& name, const std::string& game_csproj) {
    return "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
           "  <!-- The project's editor code on Jage.Editor: the JAGE editor compiles and loads it, and no build of the game carries it (JAGE manual, chapter 14). -->\n"
           "  <PropertyGroup>\n"
           "    <AssemblyName>" + name + ".Editor</AssemblyName>\n"
           "    <RootNamespace>" + name + ".Editor</RootNamespace>\n"
           "    <JageEditor>true</JageEditor>\n"
           "  </PropertyGroup>\n"
           "  <ItemGroup>\n"
           "    <ProjectReference Include=\"../" + std::string(kCodeFolder) + "/" + game_csproj + "\" />\n"
           "  </ItemGroup>\n"
           "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
           "</Project>\n";
}

// a package's project file has a Directory.Build.props between it and the package's folder that brings in the engine's
bool imports_engine_props(const std::string& csproj, const std::string& folder, std::string& error) {
    std::string dir(platform::parent_path(csproj)), file;
    const std::string root = platform::resolved_path(folder);
    while (platform::detail::root_contains(dir, root)) {
        file = platform::join(dir, "Directory.Build.props");
        if (platform::exists(file) || dir == root) break;
        dir = std::string(platform::parent_path(dir));
    }
    std::string text;
    if (!platform::read_text(file, text) || text.find("$(JageCSharpDir)Directory.Build.props") == std::string::npos) {
        error = file + " does not import the engine's properties: add <Import Project=\"$(JageCSharpDir)Directory.Build.props\" />";
        return false;
    }
    return true;
}

// the project files: found, or written once from the project's name
// The folder beside `source` whose project a call writes with the game's.
enum class Beside : std::uint8_t { None, Tests, Editor };

bool ensure_project_files(const std::string& project, Beside beside, std::string& game_csproj, std::string& tests_csproj, std::string& error) {
    const bool tests = beside != Beside::None;
    const std::string code_dir = platform::join(project, kCodeFolder), tests_dir = platform::join(project, beside == Beside::Editor ? kEditorFolder : kTestsFolder);
    const std::string name = assembly_name(project);
    if (!find_project_file(code_dir, game_csproj, error)) return false;
    if (game_csproj.empty()) {
        game_csproj = name + ".csproj";
        if (!write_if_absent(platform::join(code_dir, game_csproj), game_project_text(name), error)) return false;
    }
    if (tests) {
        if (!find_project_file(tests_dir, tests_csproj, error)) return false;
        if (tests_csproj.empty()) {
            tests_csproj = name + (beside == Beside::Editor ? ".Editor.csproj" : ".Tests.csproj");
            if (!write_if_absent(platform::join(tests_dir, tests_csproj), beside == Beside::Editor ? editor_project_text(name, game_csproj) : tests_project_text(name, game_csproj), error)) return false;
        }
    }
    if (!assets::write_package_references(project, platform::join(code_dir, game_csproj), error)) return false;
    const bool code_has_props = platform::exists(platform::join(code_dir, "Directory.Build.props"));
    const bool tests_have_props = !tests || platform::exists(platform::join(tests_dir, "Directory.Build.props"));
    if (!(code_has_props && tests_have_props) && !write_if_absent(platform::join(project, "Directory.Build.props"), kProps, error)) return false;
    // a props file of the game's own is kept, and it has to bring the engine's in: without them a project has no target framework and no output path
    for (const std::string& dir : {code_dir, tests ? tests_dir : code_dir}) {
        const std::string own = platform::join(dir, "Directory.Build.props");
        const std::string file = platform::exists(own) ? own : platform::join(project, "Directory.Build.props");
        std::string text;
        if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
        if (text.find("$(JageCSharpDir)Directory.Build.props") == std::string::npos) {
            error = file + " does not import the engine's properties: add <Import Project=\"$(JageCSharpDir)Directory.Build.props\" /> to it, as the file `jage script build` writes for a project without one does";
            return false;
        }
    }
    std::vector<assets::GamePackage> packages;
    if (!assets::read_packages(project, packages, error)) return false;
    for (const auto& package : packages)
        if (!package.project.empty() && !imports_engine_props(package.project, package.folder, error)) return false;
    return true;
}

std::string solution_file(const std::string& root) { return platform::join(root, "cache/code/" + assembly_name(root) + ".slnx"); }
std::string xml_attribute(std::string_view value) {
    std::string out;
    for (const char c : value) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

// The projects of a game in one solution, for a code editor that opens one file (manual 14, "Code editors"); a game with its `source` alone needs none.
bool write_solution(const std::string& root, const std::string& game_csproj, const std::string& tests_csproj, const std::string& editor_csproj, std::string& error) {
    const std::string file = solution_file(root);
    if (tests_csproj.empty() && editor_csproj.empty()) {
        if (platform::exists(file) && !platform::remove_file(file)) { error = "cannot remove " + file; return false; }
        return true;
    }
    std::string text = "<Solution>\n";
    for (const auto& [folder, csproj] : {std::pair{kCodeFolder, &game_csproj}, std::pair{kEditorFolder, &editor_csproj}, std::pair{kTestsFolder, &tests_csproj}})
        if (!csproj->empty()) text += "  <Project Path=\"../../" + std::string(folder) + "/" + xml_attribute(*csproj) + "\" />\n";
    text += "</Solution>\n";
    if (!platform::create_directories(std::string(platform::parent_path(file)))) { error = "cannot create the folder of " + file; return false; }
    return write_if_changed(file, text, error);
}

// The tests project of a package of the project's closure, which jage script test --package compiles and runs (manual 45), spelled as
// the props file names it; the game's own project files stay as they are.
bool package_tests_project(const std::string& project, const std::string& name, std::string& csproj, std::string& error) {
    std::vector<assets::GamePackage> packages;
    if (!assets::read_packages(project, packages, error)) return false;
    const auto it = std::ranges::find(packages, name, &assets::GamePackage::name);
    if (it == packages.end()) { error = "--package " + name + ": the project's packages hold no package of that name"; return false; }
    if (it->source == "legacy") { error = "--package " + name + ": this engine reads a package's tests only from dependencies: jage package migrate moves the packages rows there"; return false; }
    if (it->tests.empty()) { error = "package " + name + " has no tests: its package.json names no tests project"; return false; }
    if (!assets::write_package_props(project, error)) return false;
    for (const auto& package : packages)
        if (!package.project.empty() && !imports_engine_props(package.project, package.folder, error)) return false;
    std::string resolved_csproj;
    if (!platform::ResolvedRoot(it->folder).inside(it->tests, resolved_csproj, error) || !imports_engine_props(resolved_csproj, it->folder, error)) return false;
    csproj = platform::normalize(platform::join(it->folder, it->tests));
    return true;
}

using XmlEvent = ProjectXmlEvent;

bool xml_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// the five named entities and character references; false for any other
bool xml_unescape(std::string_view raw, std::string& out) {
    out.clear();
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '&') { out += raw[i]; continue; }
        const std::size_t end = raw.find(';', i);
        if (end == std::string_view::npos) return false;
        const std::string_view e = raw.substr(i + 1, end - i - 1);
        if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos") out += '\'';
        else if (e.size() > 1 && e[0] == '#') {
            const bool hex = e[1] == 'x';
            const std::string digits(e.substr(hex ? 2 : 1));
            if (digits.empty() || digits.find_first_not_of(hex ? "0123456789abcdefABCDEF" : "0123456789") != std::string::npos || digits.size() > 6) return false;
            unsigned long cp = 0;
            for (const char d : digits) cp = cp * (hex ? 16u : 10u) + static_cast<unsigned long>(d <= '9' ? d - '0' : (d | 0x20) - 'a' + 10);
            if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            text::utf8_append(out, static_cast<char32_t>(cp));
        } else return false;
        i = end;
    }
    return true;
}

// A project or build file as XML events: comments, processing instructions and CDATA read as XML has them; false with `why` for a form it
// cannot read (an unclosed tag or comment, an attribute without '=' or quotes, an entity it does not know, a DOCTYPE that could define one).
bool read_xml(const std::string& text, std::vector<XmlEvent>& out, std::string& why) {
    const std::size_t n = text.size();
    std::size_t i = 0;
    const auto fail = [&](std::size_t at, const char* what) {
        why = std::string(what) + " at byte " + std::to_string(at);
        return false;
    };
    while (i < n) {
        const std::size_t lt = text.find('<', i);
        if (lt != i) {
            XmlEvent t;
            if (!xml_unescape(std::string_view(text).substr(i, (lt == std::string::npos ? n : lt) - i), t.text)) return fail(i, "an entity it does not know");
            out.push_back(std::move(t));
            if (lt == std::string::npos) break;
        }
        if (text.compare(lt, 4, "<!--") == 0) {
            const std::size_t end = text.find("-->", lt + 4);
            if (end == std::string::npos) return fail(lt, "an unclosed comment");
            i = end + 3;
            continue;
        }
        if (text.compare(lt, 9, "<![CDATA[") == 0) {
            const std::size_t end = text.find("]]>", lt + 9);
            if (end == std::string::npos) return fail(lt, "an unclosed CDATA section");
            XmlEvent t;
            t.text = text.substr(lt + 9, end - lt - 9);
            out.push_back(std::move(t));
            i = end + 3;
            continue;
        }
        if (text.compare(lt, 2, "<?") == 0) {
            const std::size_t end = text.find("?>", lt + 2);
            if (end == std::string::npos) return fail(lt, "an unclosed processing instruction");
            i = end + 2;
            continue;
        }
        if (text.compare(lt, 2, "<!") == 0) return fail(lt, "a DOCTYPE");
        XmlEvent e;
        std::size_t j = lt + 1;
        e.kind = j < n && text[j] == '/' ? XmlEvent::Kind::End : XmlEvent::Kind::Start;
        if (e.kind == XmlEvent::Kind::End) ++j;
        const std::size_t name_from = j;
        while (j < n && !xml_space(text[j]) && text[j] != '>' && text[j] != '/' && text[j] != '=') ++j;
        e.name = text.substr(name_from, j - name_from);
        if (e.name.empty()) return fail(lt, "a tag without a name");
        for (;;) {
            while (j < n && xml_space(text[j])) ++j;
            if (j >= n) return fail(lt, "an unclosed tag");
            if (text[j] == '>') { ++j; break; }
            if (text[j] == '/' && e.kind == XmlEvent::Kind::Start && j + 1 < n && text[j + 1] == '>') { e.self_closing = true; j += 2; break; }
            if (e.kind == XmlEvent::Kind::End) return fail(lt, "an end tag with attributes");
            const std::size_t attr_from = j;
            while (j < n && !xml_space(text[j]) && text[j] != '=' && text[j] != '>' && text[j] != '/') ++j;
            const std::string attr = text.substr(attr_from, j - attr_from);
            while (j < n && xml_space(text[j])) ++j;
            if (attr.empty() || j >= n || text[j] != '=') return fail(attr_from, "an attribute without '='");
            ++j;
            while (j < n && xml_space(text[j])) ++j;
            if (j >= n || (text[j] != '"' && text[j] != '\'')) return fail(attr_from, "an attribute value without quotes");
            const char quote = text[j];
            const std::size_t close = text.find(quote, j + 1);
            if (close == std::string::npos) return fail(attr_from, "an unclosed attribute value");
            std::string value;
            if (!xml_unescape(std::string_view(text).substr(j + 1, close - j - 1), value)) return fail(attr_from, "an entity it does not know");
            e.attributes.emplace_back(attr, std::move(value));
            j = close + 1;
        }
        out.push_back(std::move(e));
        i = j;
    }
    return true;
}

bool same_name(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}

// the parts of an item list `a;b;c`, each trimmed, the empty ones left out
std::vector<std::string> item_list(const std::string& value) {
    std::vector<std::string> out;
    std::size_t from = 0;
    while (from <= value.size()) {
        const std::size_t end = std::min(value.find(';', from), value.size());
        std::size_t a = from, b = end;
        while (a < b && xml_space(value[a])) ++a;
        while (b > a && xml_space(value[b - 1])) --b;
        if (b > a) out.push_back(value.substr(a, b - a));
        from = end + 1;
    }
    return out;
}

// One input of a build: its name relative to the project root, NFC ('../' outside it), and its path; `machine` for a file the upward walk
// found above the project root (or what such a file names): the stamp hashes it, the sources hash leaves it to the machine.
struct Input {
    std::string name;
    std::string path;
    bool machine = false;
    bool unseen = false;  // in a dot folder or a project's own bin/ or obj/: the stamp hashes it, the sources hash takes it from the lists
    bool output = false;  // in a project's own bin/ or obj/, where a project without the engine's output paths writes while it compiles
    bool shared = true;   // taken other than through a project's folder walk: part of every project's key
    bool operator<(const Input& o) const { return name < o.name; }
};

// Every input of a build, named relative to the project root with '/' ('../' outside it), so two machines and both roles name them alike.
struct Inputs {
    std::string root;
    std::vector<std::string> package_roots;
    std::vector<std::string> package_projects;     // a project with dependencies: the closure's projects, which cache/code/Jage.Packages.props references
    assets::CodeNames package_names;               // the same project's closure: its project files and assemblies
    std::string cache;                             // the project's cache/, never walked
    std::vector<Input> files;
    std::vector<std::string> projects;             // the project files' names
    std::map<std::string, std::size_t> seen;       // canonical path: index in files
    std::map<std::string, bool> absent;            // imports that name no file now (their appearance changes the key): machine or not
    std::set<std::string> walked;                  // project and build files read
    std::set<std::string> folders;                 // folders walked, links resolved: a link cycle ends there
    std::string why;                               // a game input it cannot follow: neither the stamp nor the sources hash is trusted
    std::string machine_why;                       // one above the root it cannot follow: the stamp is not trusted, the sources hash is
    std::string above_why;                         // a build file MSBuild imports from above the root: the sources hash is not trusted
    std::string always_why;                        // a build target of the game's own, which may read anything: it compiles every time
};

std::string relative_name(const std::string& root, const std::string& path) {
    std::vector<std::string> r, p;
    for (const std::string* src : {&root, &path}) {
        std::vector<std::string>& parts = src == &root ? r : p;
        std::string part;
        for (const char c : platform::normalize(*src) + "/") {
            if (c == '/' || c == '\\') { if (!part.empty()) parts.push_back(part); part.clear(); }
            else part += c;
        }
    }
    std::size_t common = 0;
    while (common < r.size() && common < p.size() && r[common] == p[common]) ++common;
    std::string out;
    for (std::size_t i = common; i < r.size(); ++i) out += "../";
    for (std::size_t i = common; i < p.size(); ++i) out += (i == common ? "" : "/") + p[i];
    return text::nfc(out);
}

bool inside(const std::string& root, const std::string& path) {
    const std::string p = platform::normalize_as_used(path);
    return p == root || p.starts_with(root + "/");
}

void untrusted(Inputs& in, bool machine, std::string reason) {
    std::string& slot = machine ? in.machine_why : in.why;
    if (slot.empty()) slot = std::move(reason);
}

void take_file(Inputs& in, const std::string& path, bool machine, bool unseen = false, bool output = false, bool shared = true) {
    const std::string canonical = platform::canonical_path(path);
    const auto [at, fresh] = in.seen.emplace(canonical.empty() ? platform::normalize(path) : canonical, in.files.size());
    if (!fresh) {
        if (!machine) in.files[at->second].machine = false;
        if (!unseen) in.files[at->second].unseen = false;
        if (!output) in.files[at->second].output = false;
        if (shared) in.files[at->second].shared = true;
        return;
    }
    in.files.push_back({relative_name(in.root, path), path, machine, unseen, output, shared});
}

// every file below a project's folder but the project's cache/; the bin/ and obj/ of each folder that holds a project file and every dot
// file and folder other than the analyser configurations are unseen; a linked folder counts under its link's name, once
void take_folder(Inputs& in, const std::string& dir, bool machine, bool unseen = false, bool output = false) {
    const std::string resolved = platform::resolved_path(dir);
    if (!in.folders.insert((resolved.empty() ? platform::normalize(dir) : resolved) + (unseen ? " unseen" : "") + (output ? " output" : "")).second) return;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    const bool project_folder = std::any_of(entries.begin(), entries.end(), [](const platform::FileInfo& e) { return !e.directory && e.name.ends_with(".csproj"); });
    for (const platform::FileInfo& e : entries) {
        const std::string path = platform::join(dir, e.name);
        if (platform::normalize_as_used(path) == in.cache) continue;
        const bool own_output = project_folder && e.directory && (e.name == "bin" || e.name == "obj");
        const bool skipped = assets::csharp_build_leaves_out(e.name, e.directory, project_folder);
        if (e.directory) take_folder(in, path, machine, unseen || skipped, output || own_output);
        else take_file(in, path, machine, unseen || skipped, output, false);
    }
}

// A path a project or build file names: the engine's own ($(JageCSharpDir), hashed by content), one relative to the file, or untrusted.
bool resolve_named(const std::string& value, const std::string& dir, std::string& out, bool& engine) {
    std::string v = value;
    std::replace(v.begin(), v.end(), '\\', '/');
    engine = v.starts_with("$(JageCSharpDir)");
    if (engine) return true;
    if (v.starts_with("$(JagePackagesDir)")) v = platform::join(assets::installed_packages_directory(), v.substr(std::string_view("$(JagePackagesDir)").size()));
    for (const char* own : {"$(MSBuildThisFileDirectory)", "$(MSBuildProjectDirectory)/"})
        if (v.starts_with(own)) v = v.substr(std::string_view(own).size());
    if (v.find("$(") != std::string::npos || v.find("@(") != std::string::npos || v.find("%(") != std::string::npos || v.find('*') != std::string::npos || v.find('?') != std::string::npos) return false;
    const bool rooted = v.starts_with("/") || (v.size() > 1 && v[1] == ':');
    out = platform::normalize_as_used(rooted ? v : platform::join(dir, v));
    return true;
}

// whether an item's path stays in the folder of the file that names it (no '..', not rooted, no property)
bool in_folder(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    return !value.starts_with("/") && value.find("..") == std::string::npos && !(value.size() > 1 && value[1] == ':') && value.find("$(") == std::string::npos && value.find("@(") == std::string::npos &&
           value.find("%(") == std::string::npos;
}

struct Pending {
    std::string path;
    bool machine = false;
};

// What a project or build file names: references, imports, hint paths and items outside its folder; their files join the inputs. A form
// it cannot read, an Update of an item outside the folder and a HintPath that holds more than text make the inputs untrusted.
void take_named(Inputs& in, const std::string& file, const std::string& text, bool machine, std::vector<Pending>& projects, std::vector<Pending>& builds) {
    const std::string dir(platform::parent_path(file));
    std::vector<XmlEvent> events;
    std::string xml_why;
    if (!read_xml(text, events, xml_why)) { untrusted(in, machine, file + " has a form the stamp cannot read (" + xml_why + ")"); return; }
    const auto named = [&](const std::string& value, std::string_view kind, std::string& out) {
        bool engine = false;
        if (!resolve_named(value, dir, out, engine)) { untrusted(in, machine, file + " names " + value + " through an MSBuild property, an item list or a wildcard (" + std::string(kind) + ")"); return false; }
        if (engine) return false;
        if (!platform::exists(out)) { untrusted(in, machine, file + " names " + value + ", which does not exist (" + std::string(kind) + ")"); return false; }
        return true;
    };
    constexpr std::string_view kItems[] = {"ProjectReference", "Compile", "Reference", "Analyzer", "EmbeddedResource", "AdditionalFiles", "None", "Content", "EditorConfigFiles", "GlobalAnalyzerConfigFiles"};
    std::string path;
    for (std::size_t k = 0; k < events.size(); ++k) {
        const XmlEvent& e = events[k];
        if (e.kind != XmlEvent::Kind::Start) continue;
        if (same_name(e.name, "Import")) {
            const std::string* project = e.attribute("Project");
            if (project == nullptr) continue;
            bool engine = false;
            if (!resolve_named(*project, dir, path, engine)) { untrusted(in, machine, file + " imports " + *project + " through an MSBuild property, an item list or a wildcard"); continue; }
            // the engine's own files (by content above) and the engine's location file it writes into the cache are no game input
            if (engine || path == in.cache + "/code/Jage.Engine.props") continue;
            if (platform::exists(path)) builds.push_back({path, machine});
            else if (const auto [at, fresh] = in.absent.emplace(relative_name(in.root, path), machine); !fresh && !machine) at->second = false;
            continue;
        }
        if (same_name(e.name, "HintPath")) {
            if (e.self_closing) continue;
            std::string value;
            std::size_t m = k + 1;
            for (; m < events.size() && events[m].kind == XmlEvent::Kind::Text; ++m) value += events[m].text;
            if (m >= events.size() || events[m].kind != XmlEvent::Kind::End || !same_name(events[m].name, "HintPath")) { untrusted(in, machine, file + " has a HintPath that holds more than a path"); continue; }
            const std::vector<std::string> parts = item_list(value);
            if (parts.size() == 1 && named(parts[0], "HintPath", path)) take_file(in, path, machine);
            else if (parts.size() > 1) untrusted(in, machine, file + " has a HintPath of several paths");
            continue;
        }
        if (same_name(e.name, "Target")) {
            if (!machine && in.always_why.empty()) {
                const std::string* name = e.attribute("Name");
                in.always_why = file + " has its own build target" + (name != nullptr ? " " + *name : std::string()) + ", which may read files the stamp does not see";
            }
            // what a target holds is evaluated when it runs: the compile lists name what it gave the compiler
            if (!e.self_closing)
                while (k + 1 < events.size() && !(events[k + 1].kind == XmlEvent::Kind::End && same_name(events[k + 1].name, "Target"))) ++k;
            continue;
        }
        const auto item = std::find_if(std::begin(kItems), std::end(kItems), [&](std::string_view i) { return same_name(e.name, i); });
        if (item == std::end(kItems)) continue;
        const std::string_view kind = *item;
        if (const std::string* update = e.attribute("Update"); update != nullptr)
            for (const std::string& v : item_list(*update))
                if (!in_folder(v) || kind == "ProjectReference") untrusted(in, machine, file + " updates " + v + " (" + std::string(kind) + " Update), which the stamp does not evaluate");
        const std::string* include = e.attribute("Include");
        if (include == nullptr) continue;
        for (const std::string& v : item_list(*include)) {
            if (kind == "ProjectReference") { if (named(v, kind, path)) projects.push_back({path, machine}); continue; }
            std::string value = v;
            std::replace(value.begin(), value.end(), '\\', '/');
            const bool here = in_folder(value);
            if (here && kind != "Reference") continue;  // the folder's files are taken anyway
            if (kind == "Reference" && value.find('/') == std::string::npos && value.find('.') == std::string::npos) continue;  // a framework reference by name
            if (kind == "Reference" && here && !platform::exists(platform::join(dir, value))) continue;
            if (named(value, kind, path)) take_file(in, path, machine);
        }
    }
}

// the nearest of each file MSBuild or the compiler reads above a folder, and the analyser configurations on the way up; a folder outside
// the project root (other than the project's own) is the machine's
void take_above(Inputs& in, const std::string& dir, bool machine, std::vector<Pending>& builds) {
    const auto machine_dir = [&](const std::string& d) { return machine || (d != dir && !inside(in.root, d) && std::ranges::none_of(in.package_roots, [&](const std::string& root) { return inside(root, d); })); };
    for (const std::string& candidate : msbuild_files_above(dir)) {
        const std::string d(platform::parent_path(candidate));
        if (!machine && machine_dir(d) && in.above_why.empty())
            in.above_why = candidate + " lies above the project root and MSBuild reads it into the build: move it into the project or out of the folders above it";
        // MSBuild's response file holds switches, no XML: its bytes are the input
        if (platform::file_name(candidate) == "Directory.Build.rsp") take_file(in, candidate, machine_dir(d));
        else builds.push_back({candidate, machine_dir(d)});
    }
    for (std::string d = dir; !d.empty();) {
        for (const char* f : {".editorconfig", ".globalconfig", "NuGet.config", "nuget.config", "packages.lock.json"})
            if (const std::string candidate = platform::join(d, f); platform::exists(candidate)) take_file(in, candidate, machine_dir(d));
        const std::string up(platform::parent_path(d));
        if (up == d) break;
        d = up;
    }
}

// Adds the inputs of the build of `root_csproj` to `in`: its ProjectReference closure, each project's folder and what each project and
// build file names, and the build files above each folder. A second call (the tests) adds only what the first did not take.
bool collect_closure(Inputs& in, const std::string& root_csproj) {
    std::vector<Pending> projects, builds;
    for (const std::string& package : in.package_projects) projects.push_back({package, false});
    if (!root_csproj.empty()) projects.push_back({platform::normalize_as_used(root_csproj), false});
    while (!projects.empty() || !builds.empty()) {
        if (!builds.empty()) {
            const Pending b = builds.back();
            builds.pop_back();
            const std::string key = "b " + platform::canonical_path(b.path);
            if (!in.walked.insert(key).second) {
                if (!b.machine && in.walked.insert(key + " game").second) {
                    std::string text;
                    take_file(in, b.path, false);
                    if (platform::read_text(b.path, text)) take_named(in, b.path, text, false, projects, builds);
                }
                continue;
            }
            if (!b.machine) in.walked.insert(key + " game");
            std::string text;
            take_file(in, b.path, b.machine);
            if (platform::read_text(b.path, text)) take_named(in, b.path, text, b.machine, projects, builds);
            continue;
        }
        const Pending p = projects.back();
        projects.pop_back();
        if (!in.walked.insert("p " + platform::canonical_path(p.path)).second) continue;
        std::string text;
        if (!platform::read_text(p.path, text)) { untrusted(in, p.machine, "it cannot read " + p.path); continue; }
        in.projects.push_back(relative_name(in.root, p.path));
        const std::string dir(platform::parent_path(p.path));
        take_file(in, p.path, p.machine, false, false, false);
        take_folder(in, dir, p.machine);
        take_named(in, p.path, text, p.machine, projects, builds);
        take_above(in, dir, p.machine, builds);
    }
    return in.why.empty();
}

// whether project.json names the game's assemblies itself (player.assemblies)
bool names_assemblies(const std::string& project) {
    std::string text;
    core::json::Value v;
    core::json::ParseError perr;
    if (platform::read_text(platform::join(project, "project.json"), text) && core::json::parse(text, v, perr))
        if (const core::json::Value* s = v.find("settings"); s != nullptr && s->type() == core::json::Type::Object)
            if (const core::json::Value* p = s->find("player"); p != nullptr && p->type() == core::json::Type::Object)
                if (const core::json::Value* a = p->find("assemblies"); a != nullptr && a->type() == core::json::Type::Array && !a->as_array().empty()) return true;
    return false;
}

// the assemblies the project names in project.json (player.assemblies)
void collect_named_assemblies(Inputs& in, const std::string& project) {
    std::string text;
    core::json::Value v;
    core::json::ParseError perr;
    if (platform::read_text(platform::join(project, "project.json"), text) && core::json::parse(text, v, perr))
        if (const core::json::Value* st = v.find("settings"); st != nullptr && st->type() == core::json::Type::Object)
            if (const core::json::Value* pl = st->find("player"); pl != nullptr && pl->type() == core::json::Type::Object)
                if (const core::json::Value* list = pl->find("assemblies"); list != nullptr && list->type() == core::json::Type::Array)
                    for (const core::json::Value& x : list->as_array())
                        if (x.type() == core::json::Type::String) {
                            const std::string path = platform::join(project, x.as_string());
                            if (!platform::exists(path)) untrusted(in, false, "project.json names the assembly " + x.as_string() + ", which does not exist");
                            else take_file(in, path, false);
                        }
}

void start_inputs(Inputs& in, const std::string& project) {
    in.root = platform::normalize_as_used(project);
    in.cache = platform::normalize_as_used(platform::join(in.root, "cache"));
    collect_named_assemblies(in, project);
    std::vector<assets::GamePackage> packages;
    std::string error;
    if (!assets::read_packages(project, packages, error)) { in.why = error; return; }
    for (const auto& package : packages) {
        in.package_roots.push_back(platform::resolved_path(package.folder));
        if (package.source != "legacy" && !package.project.empty()) {
            in.package_projects.push_back(platform::normalize(package.project));
            if (!in.package_names.project(package.project, package.name, "project", in.why)) return;
        }
        take_file(in, platform::join(package.folder, "package.json"), false);
        for (const std::string& a : package.assemblies) {
            take_file(in, platform::join(package.folder, a), false);
            if (package.source != "legacy" && !in.package_names.assembly(platform::file_name(a), package.name, "assemblies", in.why)) return;
        }
    }
}

using Digest = FileDigest;
bool digest_files(const std::vector<Input>& files, FileDigests& known, std::map<std::string, Digest>& out, std::string& error) {
    for (const Input& f : files) {
        if (out.contains(f.path)) continue;
        const Digest* d = known.of(f.path);
        if (d == nullptr) { error = "cannot read " + f.path; return false; }
        out.emplace(f.path, *d);
    }
    return true;
}

// One line per input sorted by name: its name and its digest; then one line per import that names no file. `sources`: the machine's
// files above the root left out and the CR LF form taken.
std::string input_lines(std::vector<Input> files, const std::map<std::string, bool>& absent, const std::map<std::string, Digest>& digests, bool sources) {
    std::sort(files.begin(), files.end());
    std::string key;
    for (const Input& f : files)
        if (!(sources && (f.machine || f.unseen))) key += f.name + " " + (sources ? digests.at(f.path).lf : digests.at(f.path).raw) + "\n";
    for (const auto& [name, machine] : absent)
        if (!(sources && machine)) key += name + " absent\n";
    return key;
}

std::string sources_of(const std::vector<Input>& files, const std::map<std::string, bool>& absent, const std::map<std::string, Digest>& digests) {
    return core::sha256("jage-sources-1\n" + input_lines(files, absent, digests, true)).hex();
}

// The stamp of a build: the toolchain's versions, the engine's C# files by content, the role and target OS and every input of the closure.
std::string stamp_of(const std::string& engine_key, const std::string& role, const std::vector<Input>& files, const std::map<std::string, bool>& absent, const std::map<std::string, Digest>& digests) {
    return core::sha256(std::string(kStampVersion) + "\n" + role + "\n" + engine_key + input_lines(files, absent, digests, false)).hex();
}

// the inputs but those in a project's own bin/ and obj/, which a project without the engine's output paths writes while it compiles
std::vector<Input> without_outputs(std::vector<Input> files) {
    files.erase(std::remove_if(files.begin(), files.end(), [](const Input& f) { return f.output; }), files.end());
    return files;
}

std::string compared_of(const Inputs& in, std::size_t files, std::size_t projects) {
    std::string out = std::to_string(files) + " files of " + std::to_string(projects) + " projects";
    for (std::size_t i = 0; i < projects; ++i) out += " " + in.projects[i];
    return out;
}

// The inputs of one build, walked and read once: the game's closure (also the sources hash's), and with a tests project its closure on top.
struct Walk {
    Inputs in;
    std::vector<Input> game;
    std::map<std::string, bool> game_absent;
    std::string game_why, game_machine_why, game_above_why;
    std::size_t game_projects = 0;
    std::map<std::string, Digest> digests;
    std::string sources, sources_why;  // sources_why set: the sources hash is untrusted
};
// Every project of the game gets its packages' references, so none may share a name with them (manual 45, "C# of a package").
bool names_apart(const Inputs& in, std::string& error) {
    for (const std::string& name : in.projects) {
        const std::string path = platform::normalize(platform::join(in.root, name)), real = platform::resolved_path(path);
        const auto holds = [&](const std::string& root) { return !inside(root, in.root) && inside(root, real); };
        if (in.package_roots.empty() || !inside(in.root, path) || std::ranges::any_of(in.package_roots, holds)) continue;
        assets::CodeNames names = in.package_names;
        if (!names.project(path, {}, "project " + name, error)) return false;
    }
    return true;
}
bool walk_build(const std::string& project, const std::string& game_csproj, const std::string& tests_csproj, FileDigests& known, Walk& w, std::string& error, double* walked_s = nullptr) {
    const core::Nanoseconds t0 = core::now();
    start_inputs(w.in, project);
    (void)collect_closure(w.in, game_csproj);
    w.game = w.in.files;
    w.game_absent = w.in.absent;
    w.game_why = w.in.why;
    w.game_machine_why = w.in.machine_why;
    w.game_above_why = w.in.above_why;
    w.game_projects = w.in.projects.size();
    if (!tests_csproj.empty()) (void)collect_closure(w.in, tests_csproj);
    if (walked_s != nullptr) *walked_s = static_cast<double>(core::now() - t0) / 1e9;
    if (!names_apart(w.in, error)) return false;
    if (!digest_files(w.in.files, known, w.digests, error)) return false;
    if (w.game_why.empty() && w.game_above_why.empty()) w.sources = sources_of(w.game, w.game_absent, w.digests);
    else w.sources_why = w.game_why.empty() ? w.game_above_why : w.game_why;
    return true;
}

// what the loader names beside an assembly: the inputs hash of the build that wrote it, the game's sources hash, a split server's own, and Debug code
bool write_inputs_beside(bool debug, const std::string& assembly, const std::string& inputs, const std::string& sources, const std::string& why, std::string& error, const std::string& server = {}) {
    std::string text = "inputs " + (inputs.empty() ? std::string("untrusted") : inputs) + "\nsources " + (sources.empty() ? std::string("untrusted") : sources) + "\n";
    if (sources.empty()) text += "why " + why + "\n";
    if (!server.empty()) text += "server " + server + "\n";
    if (debug) text += "code debug\n";
    if (platform::write_text(assembly + ".inputs", text)) return true;
    error = "cannot write " + assembly + ".inputs";
    return false;
}

bool stamp_matches(const std::string& file, const std::string& stamp) {
    std::string text;
    return platform::read_text(file, text) && text == stamp;
}

// a code point a terminal or an editor does not show as itself: a direction override or isolate, a zero-width or other invisible format character
bool hidden_code_point(std::uint32_t c) {
    return c == 0x00AD || c == 0x034F || c == 0x061C || (c >= 0x115F && c <= 0x1160) || (c >= 0x17B4 && c <= 0x17B5) || (c >= 0x180B && c <= 0x180F) ||
           (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || (c >= 0xFE00 && c <= 0xFE0F) ||
           c == 0xFEFF || c == 0xFFA0 || (c >= 0xFFF9 && c <= 0xFFFB) || (c >= 0x1BCA0 && c <= 0x1BCA3) || (c >= 0x1D173 && c <= 0x1D17A) || (c >= 0xE0000 && c <= 0xE0FFF);
}

// a compiler line on one printable line: a control character is a space, a hidden one shows as <U+XXXX>, a broken byte as ?
std::string printable_line(std::string_view line) {
    std::string out;
    out.reserve(line.size());
    for (std::size_t i = 0; i < line.size();) {
        const auto b = static_cast<unsigned char>(line[i]);
        if (b < 0x80) { out.push_back(b < 0x20 || b == 0x7F ? ' ' : static_cast<char>(b)); ++i; continue; }
        const std::size_t n = b >= 0xF0 && b < 0xF5 ? 4 : b >= 0xE0 && b < 0xF0 ? 3 : b >= 0xC2 && b < 0xE0 ? 2 : 0;
        std::uint32_t c = n == 4 ? b & 0x07u : n == 3 ? b & 0x0Fu : b & 0x1Fu;
        bool whole = n != 0 && i + n <= line.size();
        for (std::size_t k = 1; whole && k < n; ++k) {
            const auto t = static_cast<unsigned char>(line[i + k]);
            whole = (t & 0xC0) == 0x80;
            c = (c << 6) | (t & 0x3Fu);
        }
        whole = whole && !(n == 3 && (c < 0x800 || (c >= 0xD800 && c <= 0xDFFF))) && !(n == 4 && (c < 0x10000 || c > 0x10FFFF));
        if (!whole) { out.push_back('?'); ++i; continue; }
        if ((c >= 0x80 && c < 0xA0) || c == 0x2028 || c == 0x2029) out.push_back(' ');
        else if (hidden_code_point(c)) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "<U+%04X>", static_cast<unsigned>(c));
            out += hex;
        } else out.append(line.substr(i, n));
        i += n;
    }
    return out;
}

constexpr std::size_t kMaxDiagnosticLines = 40;

// the lines of the compiler's output that name an error or a warning (warnings are errors in the engine's props), printable and bounded
std::string diagnostics_of(const std::string& log) {
    std::vector<std::string> all, matched;
    std::size_t at = 0;
    while (at < log.size()) {
        const std::size_t end = std::min(log.find('\n', at), log.size());
        std::string_view raw(log.data() + at, end - at);
        if (raw.ends_with('\r')) raw.remove_suffix(1);
        std::string line = printable_line(raw);
        if ((line.find("error") != std::string::npos || line.find("warning") != std::string::npos) && std::find(matched.begin(), matched.end(), line) == matched.end()) matched.push_back(line);
        all.push_back(std::move(line));
        at = end + 1;
    }
    // no line names an error: the output's last lines
    const bool none = matched.empty();
    std::vector<std::string>& shown = none ? all : matched;
    const std::size_t left_out = shown.size() > kMaxDiagnosticLines ? shown.size() - kMaxDiagnosticLines : 0;
    std::string lines;
    for (std::size_t i = none ? left_out : 0; i < (none ? shown.size() : shown.size() - left_out); ++i) lines += "\n  " + shown[i];
    if (left_out > 0) lines += "\n  (" + std::to_string(left_out) + " more lines of the compiler's output left out)";
    return lines;
}

std::string xml_property(std::string_view text) {
    std::string out;
    for (char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

std::string remap_path(std::string text, std::string_view from, std::string_view to);

void emit_analyzer_warnings(const std::string& log, std::string_view from, std::string_view to, std::vector<std::string>& notes) {
    for (std::string& line : detail::analyzer_lines(log)) {
        // a count to look at, no fault of the run that happens to compile
        const bool count = line.find(": warning JAGE0016: ") != std::string::npos;
        std::string text = remap_path(std::move(line), from, to);
        core::emit(count ? core::Severity::Info : core::Severity::Warning, "scripting", text);
        if (count) notes.push_back(std::move(text));
    }
}

// The schemas as files of the project, where Rider and Visual Studio find them by the namespace of the markup.
std::string schema_items() {
    std::string out;
    for (const core::CodeFile& f : core::code_files())
        if (f.use == core::CodeFileUse::Schema) out += "    <None Include=\"$(MSBuildThisFileDirectory)" + std::string(f.path) + "\" Link=\"cache/" + std::string(platform::file_name(f.path)) + "\" />\n";
    return out.empty() ? out : "  <ItemGroup>\n" + out + "  </ItemGroup>\n";
}

// where this machine's engine is, for an IDE that opens the project files (the project's Directory.Build.props imports it)
bool write_engine_props(const std::string& cache, bool framework, const Toolchain& tc, std::string& error) {
    return write_if_changed(platform::join(cache, "Jage.Engine.props"), "<Project>\n  <PropertyGroup>\n    <JageCSharpDir>" + xml_property(tc.csharp) + "/</JageCSharpDir>\n" + (framework ? "    <JageFramework>true</JageFramework>\n" : "") + "    <JagePackagesDir>" + xml_property(assets::installed_packages_directory()) + "/</JagePackagesDir>\n  </PropertyGroup>\n" + schema_items() + "</Project>\n", error);
}

// dotnet with the environment of the engine's own C# build and the engine named: its SDK folder, its feed, a package folder below `cache`.
// The variables are the child's alone: the editor and the MCP server compile in process, beside threads that read the environment.
bool run_dotnet(const Toolchain& tc, const std::string& cache, std::vector<std::string> args, const std::string& directory, const DotnetCallTemp& temp, platform::ProcessResult& out) {
    const std::string packages = platform::join(cache, "packages");
    std::vector<std::pair<std::string, std::string>> environment = {{"DOTNET_ROOT", tc.dotnet_home}, {"NUGET_PACKAGES", packages}, {"DOTNET_CLI_HOME", platform::join(cache, "home")}};
    for (const auto& [name, value] : dotnet_environment()) environment.emplace_back(name, value);
    temp.add_to(environment);
    for (auto& entry : platform::system_environment()) environment.push_back(std::move(entry));
    for (std::string a : {std::string("-nologo"), "-p:JageCSharpDir=" + tc.csharp + "/", "-p:JagePackagesDir=" + assets::installed_packages_directory() + "/", "-p:RestoreConfigFile=" + tc.nuget_config, "-p:RestorePackagesPath=" + packages}) args.push_back(std::move(a));
    const std::vector<std::string_view> argv(args.begin(), args.end());
    return platform::run_tied(platform::ProgramClass::ProjectBuild, tc.dotnet, argv, out, directory, environment, true);
}

std::string host_os() {
#if defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

constexpr std::string_view kDebugSuffix = "-debug";
// MSBuild's configuration, which also names a folder of the output
constexpr std::string_view configuration(bool debug) { return debug ? "Debug" : "Release"; }

// the role, the target OS and the configuration of a compile: a client of this host keeps the plain output folder, every other one its own suffix
std::string variant_suffix(const CodeBuild& build) {
    const std::string os = build.target_os.empty() ? host_os() : build.target_os;
    std::string suffix;
    if (build.server || os != host_os()) suffix = "-" + std::string(build.server ? "server" : "client") + "-" + os;
    if (!build.development) suffix += "-shipping";
    if (build.debug) suffix += kDebugSuffix;
    return suffix;
}

// always global: a global property wins over a project file or the environment, so the stamp names what was compiled
void add_role(const CodeBuild& build, std::vector<std::string>& args) {
    args.push_back(std::string("-p:JageDevelopment=") + (build.development ? "true" : "false"));
    args.push_back(std::string("-p:JageTargetRole=") + (build.server ? "server" : "client"));
    args.push_back("-p:JageTargetOs=" + (build.target_os.empty() ? host_os() : build.target_os));
    args.push_back("-p:JageObjSuffix=" + variant_suffix(build));
    if (!build.debug) return;
    // the assembly loads as a stream, so its symbols lie inside it; without a path map they name files a debugger opens
    for (const char* property : {"-p:Optimize=false", "-p:DebugSymbols=true", "-p:DebugType=embedded", "-p:PathMap="}) args.emplace_back(property);
}

// The sources hash compares the same tree across roles and development settings.
constexpr std::string_view kRoleDefine = "JAGE_SERVER";

// A C# file whose CR LF may sit in a string's value (a verbatim or raw literal) keeps its bytes: the compiled string would differ.
bool newline_sensitive(const std::vector<std::uint8_t>& bytes) {
    const std::string_view t(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return t.find("@\"") != std::string_view::npos || t.find("@$\"") != std::string_view::npos || t.find("\"\"\"") != std::string_view::npos;
}

std::string lf_digest(const std::vector<std::uint8_t>& bytes) {
    if (std::find(bytes.begin(), bytes.end(), std::uint8_t{0}) != bytes.end()) return core::sha256(bytes).hex();
    std::vector<std::uint8_t> lf;
    lf.reserve(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i) if (!(bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n')) lf.push_back(bytes[i]);
    return core::sha256(lf).hex();
}

std::string sorted_defines(std::string_view value) {
    std::set<std::string> defines;
    std::string part;
    for (const char c : std::string(value) + ";") {
        if (c == ';' || c == ',') {
            while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.pop_back();
            std::size_t b = 0;
            while (b < part.size() && (part[b] == ' ' || part[b] == '\t')) ++b;
            if (b < part.size() && part.substr(b) != kRoleDefine && part.substr(b) != "JAGE_DEVELOPMENT") defines.insert(part.substr(b));
            part.clear();
        } else {
            part += c;
        }
    }
    std::string out;
    for (const std::string& d : defines) out += (out.empty() ? "" : ";") + d;
    return out;
}

std::string beside_value(std::string_view path, std::string_view word);

// what a PathMap maps to, in order: the paths it maps from are this machine's
std::string mapped_sides(std::string_view value) {
    std::string out;
    for (std::size_t at = 0; at <= value.size();) {
        const std::size_t end = std::min(value.find(',', at), value.size());
        const std::string_view pair = value.substr(at, end - at);
        if (const std::size_t eq = pair.rfind('='); eq != std::string_view::npos) out += (out.empty() ? "" : ",") + std::string(pair.substr(eq + 1));
        at = end + 1;
    }
    return out;
}

bool is_sources_hash(std::string_view v) { return v.size() == 64 && v.find_first_not_of("0123456789abcdef") == std::string_view::npos; }

// a path with its folder resolved (symlinks, Windows junctions) and its own name kept, so a linked file keeps the name it is compiled by
struct Resolver {
    std::map<std::string, std::string> folders;
    std::string folder(const std::string& dir) {
        const std::string d = platform::normalize(dir);
        const auto it = folders.find(d);
        if (it != folders.end()) return it->second;
        const std::string c = platform::resolved_path(d);
        return folders[d] = c.empty() ? d : platform::normalize_as_used(c);
    }
    std::string path(const std::string& p) {
        const std::string n = platform::normalize(p);
        const std::string_view parent = platform::parent_path(n);
        return parent.empty() ? n : platform::join(folder(std::string(parent)), platform::file_name(n));
    }
};

bool under(const std::string& path, const std::string& dir) {
    if (dir.empty()) return false;
    const std::string d = platform::normalize(dir);
    const std::string p = platform::normalize(path);
    return p.starts_with(d.ends_with("/") ? d : d + "/");
}

std::string below(const std::string& path, const std::string& dir) {
    const std::string d = platform::normalize(dir);
    return platform::normalize(path).substr(d.ends_with("/") ? d.size() : d.size() + 1);
}

// The compile lists one stamped build left (JageWriteCompileInputs in the engine's Directory.Build.props), by project file.
struct CompileLists {
    std::map<std::string, std::vector<std::string>> by_project;
};
void read_compile_lists(const std::string& dir, CompileLists& out, Resolver& resolve) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".inputs")) continue;
        std::string text;
        if (!platform::read_text(platform::join(dir, e.name), text)) continue;
        std::vector<std::string> lines;
        std::string project;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t end = std::min(text.find('\n', at), text.size());
            std::string line = text.substr(at, end - at);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("project ")) project = resolve.path(line.substr(8));
            else if (!line.empty()) lines.push_back(std::move(line));
            at = end + 1;
        }
        if (!project.empty()) out.by_project[project] = std::move(lines);
    }
}

// What one project's compiler was given, as key lines: the properties above, and every file it read by a name that is the same on
// every machine and in both roles, with its digest. The engine's and the toolchain's files are the engine build's part and stay out.
struct CompiledKey {
    Resolver& resolve;
    std::string root, packages, csharp, dotnet;  // resolved
    const CompileLists& lists;
    std::string why;
    std::vector<std::string> package_roots;
    bool project_key(const std::string& csproj, std::string& key, int depth);
};

bool CompiledKey::project_key(const std::string& csproj, std::string& key, int depth) {
    const auto it = lists.by_project.find(resolve.path(csproj));
    if (it == lists.by_project.end()) {
        why = "the build left no compile list for " + csproj + ": its project must import the engine's Directory.Build.props";
        return false;
    }
    if (depth > 64) { why = "the project references of " + csproj + " go deeper than 64"; return false; }
    std::string intermediate, generated;
    bool engine_writer = false, emitted = false;
    for (const std::string& l : it->second) {
        if (l.starts_with("intermediate ")) intermediate = resolve.folder(l.substr(13));
        else if (l.starts_with("generated ")) generated = resolve.folder(l.substr(10));
        else if (l == "writer jage-compile-inputs-1") engine_writer = true;
        else if (l == "emit true") emitted = true;
    }
    // a list the engine's target did not write, or a build that keeps no generator output, says less than the compiler was given
    if (!engine_writer || !emitted) {
        why = csproj + (engine_writer ? " keeps no generator output (EmitCompilerGeneratedFiles is not true)" : " has a compile list the engine's JageWriteCompileInputs did not write");
        return false;
    }
    // the analysers of the engine and the toolchain: their generated code is the engine build's part
    std::set<std::string> engine_generators;
    for (const std::string& l : it->second)
        if (l.starts_with("analyzer ")) {
            const std::string path = resolve.path(l.substr(9));
            if (under(path, csharp) || under(path, dotnet)) {
                const std::string_view file = platform::file_name(path);
                engine_generators.insert(std::string(file.substr(0, file.size() - platform::extension(path).size())));
            }
        }
    std::vector<std::string> out;
    std::string decomposed;      // a compiled name that is not in NFC: hashed in NFC, as decided
    bool caller_path = false;    // a compiled file that can see its own name ([CallerFilePath])
    const auto name_of = [&](const std::string& given, std::string& name) {
        const std::string path = resolve.path(given);
        if (!generated.empty() && under(path, generated)) name = "generated/" + below(path, generated);
        else if (!intermediate.empty() && under(path, intermediate)) name = "obj/" + below(path, intermediate);
        else if (under(path, packages)) name = "packages/" + below(path, packages);
        else name = relative_name(root, path);
        const std::string spelt = under(path, root) ? below(path, root) : std::string(platform::file_name(path));
        if (spelt != text::nfc(spelt) && decomposed.empty()) decomposed = name;
        return true;
    };
    const auto file_line = [&](std::string_view kind, const std::string& path, std::string_view extra, bool text_form) {
        std::string name;
        if (!name_of(path, name)) return false;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(path, bytes)) { why = "cannot read " + path + ", which the compiler of " + csproj + " read"; return false; }
        const std::string digest = text_form && !newline_sensitive(bytes) ? lf_digest(bytes) : core::sha256(bytes).hex();
        if (kind == "compile" && std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find("CallerFilePath") != std::string_view::npos) caller_path = true;
        out.push_back(std::string(kind) + " " + name + (extra.empty() ? std::string() : " " + std::string(extra)) + " " + digest);
        return true;
    };
    for (const std::string& l : it->second) {
        const std::size_t space = l.find(' ');
        const std::string kind = l.substr(0, space), given = space == std::string::npos ? std::string() : l.substr(space + 1);
        const std::string value = kind == "property" || kind == "resource" || kind == "reference" ? given : resolve.path(given);
        if (kind == "property") {
            const std::size_t eq = value.find('=');
            const std::string name = value.substr(0, eq), v = eq == std::string::npos ? std::string() : value.substr(eq + 1);
            out.push_back("property " + name + "=" + (name == "DefineConstants" ? sorted_defines(v) : name == "PathMap" ? mapped_sides(v) : v));
        } else if (kind == "compile") {
            if (!file_line(kind, value, {}, platform::extension(value) == ".cs")) return false;
        } else if (kind == "additional" || kind == "keyfile") {
            if (!file_line(kind, value, {}, false)) return false;
        } else if (kind == "responsefile") {
            why = csproj + " passes the compiler the response file " + value + ", whose options and files the sources hash does not follow";
            return false;
        } else if (kind == "resource") {
            const std::size_t bar = value.find('|');
            const std::string path = resolve.path(value.substr(0, bar));
            const std::string names = bar == std::string::npos ? std::string() : value.substr(bar + 1);
            if (!file_line(kind, path, names, false)) return false;
        } else if (kind == "config") {
            // the generated one holds this machine's paths (what it passes a generator shows in its output); the engine's and the toolchain's are the engine build's part
            if (under(value, intermediate) || under(value, csharp) || under(value, dotnet)) continue;
            if (!inside(root, value) && std::ranges::none_of(package_roots, [&](const std::string& folder) { return inside(folder, value); })) {
                why = csproj + " was given the analyser configuration " + value + ", outside the project, the engine and the toolchain: a game's build reads none from above its root";
                return false;
            }
            if (!file_line(kind, value, {}, true)) return false;
        } else if (kind == "analyzer") {
            if (under(value, csharp) || under(value, dotnet)) continue;
            if (!file_line(kind, value, {}, false)) return false;
        } else if (kind == "reference") {
            const std::size_t bar = value.find('|');
            const std::string given_source = bar == std::string::npos ? std::string() : value.substr(bar + 1);
            const std::string path = resolve.path(value.substr(0, bar)), source = given_source.empty() ? std::string() : resolve.path(given_source);
            if (under(path, csharp)) continue;
            if (under(path, dotnet)) { out.push_back("reference toolchain/" + below(path, dotnet)); continue; }
            if (!source.empty() && !lists.by_project.contains(source)) {
                why = "the referenced project " + relative_name(root, source) + " left no compile list: its project must import the engine's Directory.Build.props";
                return false;
            }
            if (!source.empty()) {
                std::string sub;
                if (!project_key(source, sub, depth + 1)) return false;
                out.push_back("project " + relative_name(root, source) + " " + core::sha256(sub).hex());
                continue;
            }
            if (!file_line(kind, path, {}, false)) return false;
        }
    }
    // what the game's own generators and those of its packages wrote: their output is compiled code
    if (!generated.empty() && platform::is_directory(generated)) {
        std::vector<std::string> files;
        std::vector<std::string> pending{generated};
        while (!pending.empty()) {
            const std::string d = pending.back();
            pending.pop_back();
            std::vector<platform::FileInfo> entries;
            if (!platform::list_directory(d, entries)) continue;
            for (const platform::FileInfo& e : entries) {
                const std::string path = platform::join(d, e.name);
                if (e.directory) {
                    if (d != generated || !engine_generators.contains(e.name)) pending.push_back(path);
                } else {
                    files.push_back(path);
                }
            }
        }
        for (const std::string& f : files)
            if (!file_line("generated", f, {}, false)) return false;
    }
    if (!decomposed.empty() && caller_path) {
        why = "the file name " + decomposed + " is not in NFC and the code reads file names through CallerFilePath, which gives them as they are spelt";
        return false;
    }
    std::sort(out.begin(), out.end());
    for (const std::string& l : out) key += l + "\n";
    return true;
}

// the toolchain a compile would take; without an SDK on this machine what the engine holds, and nothing is fetched for a hash
bool hash_toolchain(Toolchain& tc, std::string& error) { return find_toolchain(tc, error) || find_csharp(tc, error); }

// The game's code from what its compiler was given (manual 39, "The sources hash"); false with `why` when a part cannot be named.
bool compiled_sources(const Toolchain& tc, const std::string& root, const std::string& packages, const std::string& lists_dir, const std::string& game_csproj, std::string& hash, std::string& why) {
    CompileLists lists;
    Resolver resolve;
    read_compile_lists(lists_dir, lists, resolve);
    {
        const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // the .NET folder's own name on disk
        (void)resolve.folder(tc.dotnet_home);
    }
    CompiledKey k{resolve, resolve.folder(root), resolve.folder(packages), resolve.folder(tc.csharp), resolve.folder(tc.dotnet_home), lists, {}, {}};
    std::vector<assets::GamePackage> game_packages;
    if (!assets::read_packages(root, game_packages, why)) return false;
    for (const auto& package : game_packages) k.package_roots.push_back(resolve.folder(package.folder));
    std::string key;
    if (!k.project_key(game_csproj, key, 0)) { why = k.why; return false; }
    hash = core::sha256("jage-sources-2\n" + key).hex();
    return true;
}

// A path compared as the file system compares it: case-insensitive on Windows and macOS.
std::string path_key(std::string path) {
#if defined(_WIN32) || defined(__APPLE__)
    for (char& ch : path)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
#endif
    return path;
}

// Check the evaluated references against the projects and file references that reached this role's compiler.
bool role_references(const std::string& root, const std::string& lists_dir, bool server, bool& split, std::string& why) {
    CompileLists lists;
    Resolver resolve;
    read_compile_lists(lists_dir, lists, resolve);
    const std::string base = resolve.folder(root);
    const std::string target = server ? "server" : "client", other = server ? "client" : "server";
    std::map<std::string, std::string> roles, excluded;
    std::set<std::string> assemblies;
    for (const auto& [project, lines] : lists.by_project)
        for (const std::string& l : lines) {
            const bool kept = l.starts_with("roleref ");
            if (!kept && !l.starts_with("role ")) continue;
            const std::size_t from = kept ? 8 : 5, bar = l.find('|');
            const std::string ref = resolve.path(l.substr(from, bar == std::string::npos ? std::string::npos : bar - from));
            const std::string role = bar == std::string::npos ? std::string() : l.substr(bar + 1);
            if (role != "server" && role != "client") {
                why = relative_name(base, project) + " references " + relative_name(base, ref) + " with JageRole \"" + role + "\": expected client or server";
                return false;
            }
            const std::string key = path_key(ref);
            if (roles.emplace(key, role).first->second != role) {
                why = relative_name(base, ref) + " has both JageRole=\"client\" and JageRole=\"server\": give a shared project no role";
                return false;
            }
            if (role == target) continue;
            if (kept) {
                why = relative_name(base, project) + " keeps its JageRole=\"" + role + "\" reference to " + relative_name(base, ref) +
                      " in the " + target + ": it must stand before the import of Jage.Game.targets, which takes it out";
                return false;
            }
            excluded.emplace(key, relative_name(base, project));
            assemblies.insert(path_key(project_assembly(ref) + ".dll"));
        }
    split = !roles.empty();
    if (excluded.empty()) return true;
    for (const auto& [project, lines] : lists.by_project) {
        const auto owner = excluded.find(path_key(project));
        if (owner != excluded.end()) {
            why = "the " + target + "'s build compiled the " + other + "-only project " + relative_name(base, project) + " (JageRole=\"" + other + "\" in " + owner->second +
                  "): a project of the " + target + "'s closure references it without JageRole, so its code would ship in the " + target;
            return false;
        }
        for (const std::string& l : lines) {
            if (!l.starts_with("reference ")) continue;
            const std::size_t bar = l.find('|');
            if (bar != std::string::npos && bar + 1 < l.size()) continue;  // a project's output: the project is matched above
            const std::string path = l.substr(10, bar == std::string::npos ? std::string::npos : bar - 10);
            const std::string file(platform::file_name(path));
            if (assemblies.contains(path_key(file))) {
                why = relative_name(base, project) + " references " + file + ", the assembly of a " + other + "-only project, as a file: it would ship in the " + target;
                return false;
            }
        }
    }
    return true;
}

// Before a compile its lists go: a project whose target no longer runs leaves no stale list (the generator output goes in
// JageClearGeneratorOutput, only when the compiler runs, so an incremental compile stays incremental).
void clear_compile_lists(const std::string& lists_dir) {
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(lists_dir, entries))
        for (const platform::FileInfo& e : entries)
            if (!e.directory && e.name.ends_with(".inputs")) (void)platform::remove_file(platform::join(lists_dir, e.name));
}

// the project root the lists were written below: a moved project's lists name its old folder
constexpr const char* kListsRootFile = "root.txt";

std::string lists_root(const std::string& lists_dir, const std::string& root) {
    std::string text;
    if (!platform::read_text(platform::join(lists_dir, kListsRootFile), text)) return root;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text.empty() ? root : text;
}

// Every file the last compile of every project of the build was given (and what its generators wrote), by its bytes: the reuse check
// of the game, its references and the tests alike, trusted sources hash or not; a path below the lists' root is read below `root` and keyed by its place in it.
std::string lists_digest(const std::string& lists_dir, const std::string& root, FileDigests& known) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(lists_dir, entries)) return {};
    const std::string was = lists_root(lists_dir, root) + "/", now = root + "/";
    std::string was_native = was;
    std::replace(was_native.begin(), was_native.end(), '/', '\\');
    const auto relocated = [&](const std::string& path) {
        const std::string n = platform::normalize(path);
        return n.starts_with(was) ? now + n.substr(was.size()) : path;
    };
    const auto keyed = [&](const std::string& path) { return path.starts_with(now) ? "<root>/" + path.substr(now.size()) : path; };
    std::string key;
    const auto file = [&](const std::string& listed) {
        const std::string path = relocated(listed);
        const Digest* d = known.of(path);
        key += keyed(path) + " " + (d != nullptr ? d->raw : std::string("missing")) + "\n";
    };
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".inputs")) continue;
        std::string text;
        if (!platform::read_text(platform::join(lists_dir, e.name), text)) return {};
        key += "list " + e.name + "\n";
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            std::string line = text.substr(at, end - at);
            at = end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::size_t space = line.find(' ');
            const std::string kind = line.substr(0, space), value = space == std::string::npos ? std::string() : line.substr(space + 1);
            if (kind == "compile" || kind == "analyzer" || kind == "additional" || kind == "config" || kind == "keyfile" || kind == "responsefile" || kind == "reference" || kind == "resource") {
                key += kind + " ";
                file(value.substr(0, value.find('|')));
            } else if (kind == "generated") {
                std::vector<std::string> pending{relocated(value)};
                while (!pending.empty()) {
                    const std::string d = pending.back();
                    pending.pop_back();
                    std::vector<platform::FileInfo> found;
                    if (!platform::list_directory(d, found)) continue;
                    for (const platform::FileInfo& f : found) {
                        if (f.directory) pending.push_back(platform::join(d, f.name));
                        else { key += "generated "; file(platform::join(d, f.name)); }
                    }
                }
            } else {
                for (const std::string& form : {was, was_native})
                    for (std::size_t r = line.find(form); r != std::string::npos; r = line.find(form, r + 7)) line.replace(r, form.size(), "<root>/");
                key += line + "\n";
            }
        }
    }
    return key.empty() ? std::string() : core::sha256(key).hex();
}

// a path from the working folder on as the system opens it, a backslash of a POSIX name kept
std::string absolute_as_used(std::string_view path) {
    if (path.empty()) return {};
    return platform::normalize_as_used(platform::is_absolute(path) ? std::string(path) : platform::join(platform::current_directory(), path));
}

// the path's real target (symlinks on POSIX, junctions and symlinks on Windows), falling back to absolute when absent
std::string resolved(std::string_view path) {
    const std::string abs = absolute_as_used(path);
    const std::string real = platform::resolved_path(abs);
    return real.empty() ? abs : platform::normalize_as_used(real);
}

// MSBuild reads a backslash as a separator on every system, so it would build another folder than the one named
bool msbuild_reads(const std::string& path, std::string_view given, std::string& error) {
    if (!platform::backslash_in_name(path)) return true;
    error = std::string(given) + " is " + path + ", which holds a backslash: MSBuild reads it as a separator, rename the folder";
    return false;
}

bool is_path_boundary(char c) noexcept {
    return c == '/' || c == '\\' || c == ':' || c == '(' || c == ')' || c == ']' || c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void replace_prefix_in(std::string& text, std::string_view from, std::string_view to) {
    if (from.empty() || from == to) return;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        const std::size_t after = pos + from.size();
        const bool ok_before = pos == 0 || is_path_boundary(text[pos - 1]) || text[pos - 1] == '[' || text[pos - 1] == '"' || text[pos - 1] == '\'';
        const bool ok_after = after == text.size() || is_path_boundary(text[after]);
        if (ok_before && ok_after) {
            text.replace(pos, from.size(), to);
            pos += to.size();
        } else {
            pos = after;
        }
    }
}

// replaces a resolved path prefix with the caller's given path prefix in messages and returned paths
std::string remap_path(std::string text, std::string_view from, std::string_view to) {
    if (from.empty() || from == to) return text;
    replace_prefix_in(text, from, to);
    if (from.find('/') != std::string_view::npos) {
        std::string from_bs(from), to_bs(to);
        std::replace(from_bs.begin(), from_bs.end(), '/', '\\');
        std::replace(to_bs.begin(), to_bs.end(), '/', '\\');
        replace_prefix_in(text, from_bs, to_bs);
    }
    return text;
}

// a text without the white space at its end
std::string trimmed_end(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
    return text;
}

bool beside_only(std::string_view input) { return input == "engine/Jage.Testing.dll" || input == "engine/Jage.Editor.dll"; }
// the engine's files a stamp covers by content; `beside` is the assembly only a folder beside the game's compiles against
std::vector<Input> engine_inputs(const Toolchain& tc, Beside beside, bool framework = false) {
    std::vector<Input> files;
    if (framework) files.push_back({"engine/Jage.Framework.dll", platform::join(tc.csharp, "Jage.Framework.dll"), false});
    for (const char* f : {"Jage.Runtime.dll", "Jage.Analyzers.dll", "Jage.Testing.dll", "Jage.Editor.dll", "Jage.Game.targets", "Directory.Build.props"})
        if (!beside_only(std::string("engine/") + f) || (beside == Beside::Tests && std::string_view(f) == "Jage.Testing.dll") || (beside == Beside::Editor && std::string_view(f) == "Jage.Editor.dll")) files.push_back({std::string("engine/") + f, platform::join(tc.csharp, f), false});
    return files;
}
// the engine's part of a stamp: the SDK, the runtime, the runtime identifier and the engine's files; `testing` gets the line of Jage.Testing.dll or Jage.Editor.dll
std::string engine_key_of(const Toolchain& tc, const std::vector<Input>& files, const std::map<std::string, Digest>& digests, std::string& testing) {
    std::string key = tc.sdk_version + "\n" + tc.runtime_version + "\n" + tc.rid + "\n";
    for (const Input& f : files) (beside_only(f.name) ? testing : key) += f.name + " " + digests.at(f.path).raw + "\n";
    return key;
}
std::string role_of(const CodeBuild& build) { return std::string(build.server ? "server" : "client") + " " + (build.target_os.empty() ? host_os() : build.target_os) + (build.development ? " development" : " shipping") + (build.debug ? " debug" : ""); }
// Each project's key: the role, the engine, every shared input and the inputs of its own folder by content; the tests' projects add Jage.Testing.dll.
std::vector<std::pair<std::string, std::string>> project_keys(const Inputs& in, std::size_t game_projects, const std::string& head, const std::string& testing, const std::map<std::string, Digest>& digests) {
    std::vector<Input> shared;
    for (const Input& f : in.files)
        if (f.shared) shared.push_back(f);
    const std::string common = head + input_lines(shared, in.absent, digests, false);
    std::vector<std::pair<std::string, std::string>> keys;
    for (std::size_t i = 0; i < in.projects.size(); ++i) {
        const std::string dir(platform::parent_path(in.projects[i]));
        std::vector<Input> own;
        for (const Input& f : in.files)
            if (!f.shared && (dir.empty() || f.name.starts_with(dir + "/"))) own.push_back(f);
        const std::string file(platform::file_name(in.projects[i]));
        keys.emplace_back(file.substr(0, file.rfind('.')), core::sha256(common + (i < game_projects ? std::string() : testing) + "own\n" + input_lines(own, {}, digests, false)).hex());
    }
    return keys;
}

// A key file changes only with its key, or for every project when `all`: newer than the project's outputs, it makes CoreCompile run (manual 39).
bool write_keys(const std::string& keys_dir, const std::vector<std::pair<std::string, std::string>>& keys, bool all, std::string& error) {
    if (!platform::create_directories(keys_dir)) { error = "cannot create " + keys_dir; return false; }
    for (const auto& [name, key] : keys) {
        const std::string file = platform::join(keys_dir, name + ".key");
        if (std::string old; !all && platform::read_text(file, old) && old == key + "\n") continue;
        if (!platform::write_text(file, key + "\n")) { error = "cannot write " + file; return false; }
    }
    return true;
}

// any project file on the JAGE surface, compiled as it stands: its own props decide where the output goes
bool build_project_file(const CodeBuild& build, CodeResult& result, std::string& error) {
    const core::Nanoseconds t0 = core::now();
    const std::string given_csproj = absolute_as_used(build.csproj);
    const std::string csproj = resolved(build.csproj);
    if (!platform::exists(csproj) || !csproj.ends_with(".csproj")) { error = "no project file " + given_csproj; return false; }
    if (!msbuild_reads(csproj, given_csproj, error)) return false;
    Toolchain tc;
    if (!need_toolchain(tc, error)) return false;
    const std::string cache = platform::join(platform::engine_cache_directory(), "code");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::CodeCache, cache);
    if (!platform::create_directories(cache)) { error = "cannot create " + cache; return false; }
    const std::string given_dir(platform::parent_path(given_csproj));
    const std::string directory(platform::parent_path(csproj));
    std::string real_base = directory, given_base = given_dir;
    const std::string_view real_parent = platform::parent_path(directory), given_parent = platform::parent_path(given_dir);
    if (!real_parent.empty() && !given_parent.empty() && platform::file_name(directory) == platform::file_name(given_dir) && resolved(given_parent) == real_parent) {
        real_base = std::string(real_parent);
        given_base = std::string(given_parent);
    }
    // the walk from the file's folder: a project whose own inputs changed by content gets a key newer than its outputs
    const std::string keys_dir = platform::join(cache, "keys/" + core::sha256(csproj).hex().substr(0, 16) + variant_suffix(build));
    {
        Inputs in;
        in.root = directory;
        in.cache = platform::join(directory, "cache");
        (void)collect_closure(in, csproj);
        const std::vector<Input> engine_files = engine_inputs(tc, Beside::Tests);
        std::map<std::string, Digest> digests;
        std::string testing, unread;
        FileDigests known(platform::join(keys_dir, "digests.txt"), build.force);
        if (digest_files(in.files, known, digests, unread) && digest_files(engine_files, known, digests, unread)) {
            known.save();
            const std::string head = std::string(kStampVersion) + "\n" + role_of(build) + "\n" + engine_key_of(tc, engine_files, digests, testing) + testing;
            if (!write_keys(keys_dir, project_keys(in, in.projects.size(), head, std::string(), digests), build.force, error)) return false;
        }
    }
    platform::ProcessResult pr;
    // one process: the build, then the TargetPath it built, written into a file of the call's own temp folder
    const DotnetCallTemp temp;
    const std::string target_file = platform::join(temp.path(), "target-path.txt");
    std::vector<std::string> args = {"build", csproj, "-t:Build", "-c", std::string(configuration(build.debug)), "-v:minimal", "-nodeReuse:false", "-p:UseSharedCompilation=false", "-getProperty:TargetPath",
                                     "-getResultOutputFile:" + target_file, "-p:JageCompileKeysDir=" + keys_dir};
    add_role(build, args);
    if (!run_dotnet(tc, cache, args, directory, temp, pr)) { error = "cannot start " + tc.dotnet; return false; }
    result.log = pr.stdout_text + pr.stderr_text;
    result.built = true;
    if (pr.exit_code != 0) { error = "the C# did not compile (" + given_csproj + "):" + remap_path(diagnostics_of(result.log), real_base, given_base); return false; }
    emit_analyzer_warnings(result.log, real_base, given_base, result.notes);
    if (std::string target; platform::read_text(target_file, target)) result.assembly = trimmed_end(std::move(target));
    if (result.assembly.empty()) { error = "the build of " + given_csproj + " named no output path (TargetPath):" + remap_path(diagnostics_of(result.log), real_base, given_base); return false; }
    result.assembly = remap_path(platform::normalize(result.assembly), real_base, given_base);
    result.seconds = static_cast<double>(core::now() - t0) / 1e9;
    if (!platform::exists(result.assembly)) { error = "the build of " + given_csproj + " wrote no " + result.assembly; return false; }
    // a stamped build's hashes beside it are of other inputs now: the loader names this one's as unknown
    (void)platform::remove_file(result.assembly + ".inputs");
    result.content = assembly_content_hash(result.assembly);
    return true;
}

}  // namespace

std::string code_name(std::string_view text) {
    std::string out;
    for (const char c : text) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        const bool digit = c >= '0' && c <= '9';
        // a digit never starts the name or a part after a dot: each part is a C# identifier
        if (letter || (digit && !out.empty() && out.back() != '.') || (c == '.' && !out.empty() && out.back() != '.')) out += c;
    }
    while (!out.empty() && out.back() == '.') out.pop_back();
    return out.empty() ? std::string("Game") : out;
}

bool project_has_code(std::string_view project) { return has_csharp(platform::join(project, kCodeFolder)); }
namespace {
bool is_cs_ident(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
bool is_cs_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Strips C# comments and string/char literals into spaces so attribute scanning ignores non-code text.
std::string strip_cs_comments_and_literals(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    for (std::size_t i = 0; i < src.size();) {
        const char c = src[i];
        const char next = i + 1 < src.size() ? src[i + 1] : '\0';
        if (c == '/' && next == '/') {
            i += 2;
            while (i < src.size() && src[i] != '\n') ++i;
            out.push_back(' ');
            continue;
        }
        if (c == '/' && next == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            i = std::min(src.size(), i + 2);
            out.push_back(' ');
            continue;
        }
        if (c == '\'') {
            ++i;
            while (i < src.size()) {
                if (src[i] == '\\' && i + 1 < src.size()) { i += 2; continue; }
                if (src[i] == '\'') { ++i; break; }
                ++i;
            }
            out.push_back(' ');
            continue;
        }
        const bool verbatim = (c == '@' && next == '"') ||
                              (c == '$' && next == '@' && i + 2 < src.size() && src[i + 2] == '"') ||
                              (c == '@' && next == '$' && i + 2 < src.size() && src[i + 2] == '"');
        if (verbatim) {
            i += (c == '@' && next == '"') ? 2 : 3;
            while (i < src.size()) {
                if (src[i] == '"') {
                    if (i + 1 < src.size() && src[i + 1] == '"') { i += 2; continue; }
                    ++i;
                    break;
                }
                ++i;
            }
            out.push_back(' ');
            continue;
        }
        if (c == '"') {
            std::size_t quotes = 0;
            while (i + quotes < src.size() && src[i + quotes] == '"') ++quotes;
            if (quotes >= 3) {
                i += quotes;
                while (i < src.size()) {
                    if (src[i] == '"') {
                        std::size_t run = 0;
                        while (i + run < src.size() && src[i + run] == '"') ++run;
                        i += run;
                        if (run >= quotes) break;
                    } else {
                        ++i;
                    }
                }
            } else {
                ++i;
                while (i < src.size()) {
                    if (src[i] == '\\' && i + 1 < src.size()) { i += 2; continue; }
                    if (src[i] == '"') { ++i; break; }
                    ++i;
                }
            }
            out.push_back(' ');
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

bool cs_has_start_gate_attribute(std::string_view src) {
    if (src.find("StartGate") == std::string_view::npos) return false;
    const std::string clean = strip_cs_comments_and_literals(src);
    for (std::size_t i = 0; i < clean.size(); ++i) {
        if (clean[i] != '[') continue;
        std::size_t j = i + 1;
        while (j < clean.size() && is_cs_space(clean[j])) ++j;
        if (clean.compare(j, 8, "assembly") != 0 || (j + 8 < clean.size() && is_cs_ident(clean[j + 8]))) continue;
        j += 8;
        while (j < clean.size() && is_cs_space(clean[j])) ++j;
        if (j >= clean.size() || clean[j] != ':') continue;
        ++j;
        int depth = 1;
        const std::size_t body_start = j;
        while (j < clean.size() && depth > 0) {
            if (clean[j] == '[') ++depth;
            else if (clean[j] == ']') --depth;
            ++j;
        }
        const std::string_view body(clean.data() + body_start, (j > body_start ? j - body_start - (depth == 0 ? 1 : 0) : 0));
        for (std::size_t pos = body.find("StartGate"); pos != std::string_view::npos; pos = body.find("StartGate", pos + 9)) {
            if (pos > 0 && is_cs_ident(body[pos - 1])) continue;
            std::size_t end = pos + 9;
            if (body.compare(end, 9, "Attribute") == 0) end += 9;
            if (end < body.size() && is_cs_ident(body[end])) continue;
            while (end < body.size() && is_cs_space(body[end])) ++end;
            if (end < body.size() && body[end] == '(') return true;
        }
    }
    return false;
}
}  // namespace

bool project_code_mentions_start_gate(std::string_view project) {
    const std::string dir = platform::join(project, kCodeFolder);
    std::vector<std::string> files;
    (void)list_inputs(dir, "", files);
    for (const std::string& f : files) {
        if (!f.ends_with(".cs")) continue;
        std::string text;
        if (platform::read_text(platform::join(dir, f), text) && cs_has_start_gate_attribute(text)) return true;
    }
    return false;
}
bool project_has_tests(std::string_view project) { return has_csharp(platform::join(project, kTestsFolder)); }
bool project_has_editor_code(std::string_view project) { return has_csharp(platform::join(project, kEditorFolder)); }

bool write_project_files(std::string_view project, std::string& error) {
    const std::string given = absolute_as_used(project);
    const std::string root = resolved(project);
    // a call that may not look into a linked code folder would see no C# there
    if (!platform::confinement_admits_read(platform::join(root, kCodeFolder), error) || !write_code_files(root, error)) return false;
    if (!has_csharp(platform::join(root, kCodeFolder))) return true;
    std::string game_csproj, tests_csproj;
    std::string editor_csproj;
    if (!ensure_project_files(root, has_csharp(platform::join(root, kTestsFolder)) ? Beside::Tests : Beside::None, game_csproj, tests_csproj, error) ||
        (project_has_editor_code(root) && !ensure_project_files(root, Beside::Editor, game_csproj, editor_csproj, error)) ||
        !write_solution(root, game_csproj, tests_csproj, editor_csproj, error)) {
        error = remap_path(std::move(error), root, given);
        return false;
    }
    // an IDE opens the new project at once where the engine's toolchain is whole; else the first build names the engine
    Toolchain tc;
    std::string none;
    const std::string cache = platform::join(root, "cache/code");
    if (!hash_toolchain(tc, none)) return true;
    if (platform::create_directories(cache) && write_engine_props(cache, framework_enabled(root), tc, error)) return true;
    error = remap_path(std::move(error), root, given);
    return false;
}

bool write_code_files(std::string_view project, std::string& error) {
    const std::string cache = platform::join(resolved(project), "cache/code");
    if (!platform::confinement_admits_write(cache, error)) return false;
    for (const core::CodeFile& f : core::code_files()) {
        const std::string path = platform::join(cache, f.path);
        std::string text;
        f.write(text);
        if (!platform::create_directories(std::string(platform::parent_path(path)))) { error = "cannot create the folder of " + path; return false; }
        if (!write_if_changed(path, text, error)) return false;
    }
    return true;
}

namespace {
// Whether two entries of a list are one: a macro is its name, with any value, and a task its label.
bool same_entry(const core::json::Value& a, const core::json::Value& b) {
    if (a.type() == core::json::Type::Object && b.type() == core::json::Type::Object && a.find("label") != nullptr && b.find("label") != nullptr) return same_entry(*a.find("label"), *b.find("label"));
    if (a.type() != core::json::Type::String || b.type() != core::json::Type::String) return core::json::write_line(a) == core::json::write_line(b);
    const auto name = [](std::string_view text) { return text.substr(0, text.find('=')); };
    return name(a.as_string()) == name(b.as_string());
}

void merge_setting(core::json::Value& into, const std::string& key, const core::json::Value& ours, bool renew) {
    using core::json::Type;
    const core::json::Value* const found = into.find(key);
    const bool same = found != nullptr && found->type() == ours.type();
    if (ours.type() == Type::Object) {
        core::json::Value all = same ? *found : core::json::Value(core::json::Object{});
        for (const auto& [name, value] : ours.as_object()) if (renew || all.find(name) == nullptr) all.set(name, value);
        into.set(key, std::move(all));
    } else if (ours.type() == Type::Array) {
        core::json::Array all = same ? found->as_array() : core::json::Array{};
        for (const core::json::Value& v : ours.as_array()) {
            const auto stands = std::find_if(all.begin(), all.end(), [&](const core::json::Value& have) { return same_entry(have, v); });
            if (stands == all.end()) all.push_back(v);
            else if (renew && v.type() == Type::Object) for (const auto& [name, value] : v.as_object()) stands->set(name, value);
        }
        into.set(key, core::json::Value(std::move(all)));
    } else if (renew || found == nullptr) into.set(key, ours);
}

// The text without comments and without a comma before a closing bracket, both of which these files may hold.
std::string without_comments(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '"') {
            std::size_t end = i + 1;
            while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
            end = std::min(text.size(), end + 1);
            out.append(text.substr(i, end - i));
            i = end;
        } else if (text.substr(i, 2) == "//") i = std::min(text.size(), text.find('\n', i));
        else if (text.substr(i, 2) == "/*") {
            const std::size_t end = text.find("*/", i + 2);
            i = end == std::string_view::npos ? text.size() : end + 2;
        } else {
            if (text[i] == '}' || text[i] == ']')
                if (const std::size_t last = out.find_last_not_of(" \t\r\n"); last != std::string::npos && out[last] == ',') out.erase(last, 1);
            out += text[i++];
        }
    }
    return out;
}

// Drops the entries of the list `key` that `ours` knows and `wanted` lacks; the others keep their places.
void drop_outdated(core::json::Value& from, const std::string& key, bool (*ours)(const core::json::Value&), const core::json::Object& wanted) {
    const core::json::Value* const found = from.find(key);
    if (found == nullptr || found->type() != core::json::Type::Array) return;
    const auto now = std::ranges::find(wanted, key, [](const auto& row) { return std::string_view(row.first); });
    const auto lacks = [&](const core::json::Value& v) {
        return now == wanted.end() || std::ranges::none_of(now->second.as_array(), [&](const core::json::Value& w) { return same_entry(v, w); });
    };
    core::json::Array left = found->as_array();
    if (std::erase_if(left, [&](const core::json::Value& v) { return ours(v) && lacks(v); }) != 0) from.set(key, core::json::Value(std::move(left)));
}

// Merges the settings of `kinds` into the file; one with comments is never written, and the error holds the settings it needs, with what they hold there.
bool merge_file(const std::string& file, std::span<const IdeSupport> kinds, std::string& error) {
    const auto merge = [&](core::json::Value& into) {
        for (const IdeSupport& kind : kinds) {
            for (const auto& [key, ours] : kind.outdated) drop_outdated(into, key, ours, kind.settings);
            for (const auto& [key, value] : kind.settings) merge_setting(into, key, value, kind.renew);
        }
    };
    std::string text;
    core::json::Value v(core::json::Object{}), needed(core::json::Object{});
    core::json::ParseError perr;
    const auto object = [&](std::string_view of) { return core::json::parse(of, v, perr) && v.type() == core::json::Type::Object; };
    const bool there = platform::read_text(file, text);
    if (!there && platform::exists(file)) { error = "cannot read " + file + ", which stays as it is"; return false; }
    const bool plain = !there || object(text);
    if (plain || object(without_comments(text))) {
        const core::json::Value before = v;
        merge(v);
        for (const auto& [key, value] : v.as_object())
            if (const core::json::Value* had = before.find(key); had == nullptr || core::json::write_line(*had) != core::json::write_line(value)) needed.set(key, value);
        if (needed.as_object().empty()) return true;
    } else merge(needed);
    if (plain) return write_if_changed(file, core::json::write(v) + "\n", error);
    error = file + " holds comments or a syntax error and stays as it is; set in it by hand: " + core::json::write_line(needed);
    return false;
}

bool csharp_support(IdeSupport& out, std::string& error) {
    Toolchain tc;
    if (!need_toolchain(tc, error)) return false;
    // the language server finds `dotnet` on its PATH and loads the project with that SDK; DOTNET_HOST_PATH names it for MSBuild
    const std::string dotnet_dir(platform::parent_path(tc.dotnet));
#if defined(_WIN32)
    std::string system_root;
    if (!platform::get_env("SystemRoot", system_root)) system_root = "C:\\Windows";
    const std::string path = dotnet_dir + ";" + system_root + "\\System32;" + system_root + ";" + system_root + "\\System32\\Wbem";
#else
    const std::string path = dotnet_dir + ":/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
#endif
    out.extensions = {"ms-dotnettools.csharp", "ms-dotnettools.csdevkit"};
    out.renew = true;
    out.settings.emplace_back("dotnet.server.environmentVariables", core::json::Object{{"PATH", core::json::Value(path)}, {"DOTNET_HOST_PATH", core::json::Value(tc.dotnet)}});
    return true;
}
}  // namespace

bool link_engine_folders(std::string_view project, std::span<const IdeSupport> kinds, std::string& error) {
    const std::string cache = platform::join(resolved(project), "cache/code");
    for (const IdeSupport& kind : kinds)
        for (const auto& [name, folder] : kind.folders) {
            const std::string link = platform::join(cache, name), target = absolute_as_used(folder);
            std::string now;
            if (platform::read_directory_link(link, now) && platform::normalize_as_used(now) == target) continue;
            if (!platform::confinement_admits_write(cache, error)) return false;
            if (!platform::create_directories(cache) || !platform::retarget_directory_link(target, link)) {
                error = "cannot make " + link + " a link to " + target + ": code editors find nothing of the engine there";
                return false;
            }
        }
    return true;
}

bool write_ide_settings(std::string_view project, std::string& error, std::span<const IdeSupport> kinds, bool csharp_opened) {
    const std::string root = resolved(project), folder = platform::join(root, ".vscode");
    if (!platform::confinement_admits_write(folder, error)) return false;
    std::vector<IdeSupport> all(kinds.begin(), kinds.end());
    std::string failed;
    const auto took = [&](bool ok, const std::string& reason) { if (!ok) failed += (failed.empty() ? "" : "\n") + reason; };
    std::string why;
    if (csharp_opened || has_csharp(platform::join(root, kCodeFolder)) || has_csharp(platform::join(root, kTestsFolder))) {
        IdeSupport csharp;
        const bool found = csharp_support(csharp, why);
        took(found, why);
        if (found) all.push_back(std::move(csharp));
    }
    if (!all.empty()) {
        core::json::Array recommended;
        for (const IdeSupport& kind : all) for (const std::string& id : kind.extensions) recommended.emplace_back(id);
        IdeSupport extensions, version, tasks;
        extensions.settings.emplace_back("recommendations", std::move(recommended));
        core::json::Array run;
        for (const IdeSupport& kind : all) run.insert(run.end(), kind.tasks.begin(), kind.tasks.end());
        took(link_engine_folders(project, kinds, why), why);
        if (!platform::create_directories(folder)) { error = "cannot create " + folder; return false; }
        took(merge_file(platform::join(folder, "settings.json"), all, why), why);
        took(merge_file(platform::join(folder, "extensions.json"), std::span(&extensions, 1), why), why);
        if (!run.empty()) {
            version.settings.emplace_back("version", "2.0.0");
            tasks.renew = true;
            tasks.settings.emplace_back("tasks", std::move(run));
            took(merge_file(platform::join(folder, "tasks.json"), std::array{version, tasks}, why), why);
        }
    }
    if (failed.empty()) return true;
    error = std::move(failed);
    return false;
}

// The global.json dotnet would read above the project root to choose its SDK (version and paths), empty without one or with the project's own.
std::string global_json_above(const std::string& project) {
    if (platform::exists(platform::join(project, "global.json"))) return {};
    for (std::string d(platform::parent_path(project)); !d.empty();) {
        if (const std::string f = platform::join(d, "global.json"); platform::exists(f)) return f;
        const std::string up(platform::parent_path(d));
        if (up == d) break;
        d = up;
    }
    return {};
}

namespace {
// why a stamp over this walk is not trusted, empty when it is: the reason its build compiles every time
std::string stamp_why_of(const Walk& walk) { return !walk.in.why.empty() ? walk.in.why : walk.in.machine_why; }

// What a compile read, walked again: true when every input but the projects' own outputs is as it was when the stamps were made.
struct Kept {
    std::string project, game_root, tests_csproj, engine_key, testing_line, role, game, tests;
    std::vector<Input> engine_files;
};
bool inputs_still(const Kept& k, FileDigests& known, std::string& error) {
    Walk after;
    return walk_build(k.project, k.game_root, k.tests_csproj, known, after, error) && digest_files(k.engine_files, known, after.digests, error) &&
           stamp_of(k.engine_key, k.role, without_outputs(after.game), after.game_absent, after.digests) == k.game &&
           (k.tests_csproj.empty() || stamp_of(k.engine_key + k.testing_line, k.role, without_outputs(after.in.files), after.in.absent, after.digests) == k.tests);
}

// With `editor` the editor folder's project alone, against the game's as it was just built: its assembly is the result's test_assembly.
bool build_role(const CodeBuild& build, CodeResult& result, std::string& error, bool locked, bool editor = false);
}  // namespace

bool check_target_os(std::string_view os, std::string& error) {
    if (os == "macos" || os == "windows" || os == "linux") return true;
    error = "the target OS is macos, windows or linux, not " + (os.empty() ? std::string("an empty name") : std::string(os));
    return false;
}

std::string host_target_os() { return host_os(); }

bool build_project_code(const CodeBuild& build, CodeResult& result, std::string& error) {
    if (!build.target_os.empty() && !check_target_os(build.target_os, error)) {
        result = CodeResult{};
        return false;
    }
    if (build.csproj.empty() && !assets::project_has_modules(platform::absolute_path(build.project), error)) {
        result = CodeResult{};
        return false;
    }
    if (!build_role(build, result, error, false)) return false;
    if (!build.editor || build.server || !project_has_editor_code(build.project)) return true;
    CodeBuild beside = build;
    beside.tests = false;
    CodeResult r;
    if (!build_role(beside, r, result.editor_error, false, true)) return true;
    result.editor_assembly = r.test_assembly;
    result.built = result.built || r.built;
    result.seconds += r.seconds;
    result.notes.insert(result.notes.end(), r.notes.begin(), r.notes.end());
    return true;
}

namespace {
// `locked`: the caller holds the project's build lock (a server building its client inside its own lock)
bool build_role(const CodeBuild& build, CodeResult& result, std::string& error, bool locked, bool editor) {
    result = CodeResult{};
    if (!build.csproj.empty()) return build_project_file(build, result, error);
    const core::Nanoseconds t0 = core::now();
    const bool package_tests = !build.package.empty();
    const bool alone = package_tests || editor;  // the game's stamp, lists and assembly stay as they are
    const bool tests = build.tests || alone;
    if (build.tests && package_tests) { error = "--tests and --package name two tests projects: give one"; return false; }
    const std::string given = absolute_as_used(build.project);
    const std::string project = resolved(build.project);
    if (!platform::exists(platform::join(project, "project.json"))) { error = "no project.json in " + given; return false; }
    if (!msbuild_reads(project, given, error)) return false;
    if (const std::string above = global_json_above(project); !above.empty()) {
        error = above + " lies above the project root and dotnet reads it to choose the .NET SDK (its version and its paths): move it into the project or out of the folders above it";
        return false;
    }
    const std::string code_dir = platform::join(project, kCodeFolder), given_code_dir = platform::join(given, kCodeFolder);
    std::string tests_dir = platform::join(project, editor ? kEditorFolder : kTestsFolder), given_tests_dir = platform::join(given, editor ? kEditorFolder : kTestsFolder);
    if (!package_tests && !platform::confinement_admits_read(code_dir, error)) return false;
    if ((build.tests || editor) && !platform::confinement_admits_read(tests_dir, error)) return false;
    if (!package_tests && !has_csharp(code_dir)) {  // screens alone get the files for their code editor too
        if (!write_code_files(project, error)) { error = remap_path(std::move(error), project, given); return false; }
        error = "the project has no C#: no .cs file below " + given_code_dir;
        return false;
    }
    if (build.tests && !has_csharp(tests_dir)) { error = "the project has no tests: no .cs file below " + given_tests_dir; return false; }
    Toolchain tc;
    if (!need_toolchain(tc, error)) return false;

    // a package's tests build only that project and what it references: the game's project, stamp and assembly stay as they are
    std::string game_csproj, tests_csproj;
    if (package_tests) {
        std::string package_csproj;
        if (!package_tests_project(project, build.package, package_csproj, error)) {
            error = remap_path(std::move(error), project, given);
            return false;
        }
        tests_dir = std::string(platform::parent_path(package_csproj));
        given_tests_dir = remap_path(tests_dir, project, given);
        tests_csproj = std::string(platform::file_name(package_csproj));
    } else if (!ensure_project_files(project, editor ? Beside::Editor : build.tests ? Beside::Tests : Beside::None, game_csproj, tests_csproj, error)) {
        error = remap_path(std::move(error), project, given);
        return false;
    }
    const std::string game_root = package_tests ? std::string() : platform::join(code_dir, game_csproj);

    const std::string cache = platform::join(project, "cache/code");
    const std::string given_cache = platform::join(given, "cache/code");
    const std::string suffix = variant_suffix(build);
    const auto output = [&](const std::string& root_cache, const std::string& dir, const std::string& csproj) {
        return platform::join(root_cache, "csharp/out" + suffix + "/" + stem(csproj) + "/" + std::string(configuration(build.debug)) + "/net10.0/" + project_assembly(platform::join(dir, csproj)) + ".dll");
    };
    if (!package_tests) result.assembly = output(given_cache, code_dir, game_csproj);
    if (tests) result.test_assembly = output(given_cache, tests_dir, tests_csproj);
    const std::string& built_assembly = alone ? result.test_assembly : result.assembly;
    if (!platform::create_directories(cache)) { error = "cannot create " + given_cache; return false; }
    if (!write_code_files(project, error) || !write_engine_props(cache, framework_enabled(project), tc, error)) { error = remap_path(std::move(error), project, given); return false; }

    const std::string role = role_of(build);
    const std::vector<Input> engine_files = engine_inputs(tc, editor ? Beside::Editor : tests ? Beside::Tests : Beside::None, framework_enabled(project));
    Walk walk;
    CodeCheck& check = result.check;
    FileDigests known(platform::join(cache, kDigestsFile), build.force);
    // what the check read is kept whatever comes of the build
    struct Keep {
        FileDigests& known;
        CodeCheck& check;
        ~Keep() { known.save(); check.files = known.checked(); check.read = known.read(); }
    } keep{known, check};
    const auto since = [](core::Nanoseconds t) { return static_cast<double>(core::now() - t) / 1e9; };
    if (build.step) build.step(editor ? "checking the editor code" : "checking the game's code");
    const core::Nanoseconds walk_t0 = core::now();
    const bool walked = walk_build(project, game_root, tests ? platform::join(tests_dir, tests_csproj) : std::string(), known, walk, error, &check.walk_s) &&
                        digest_files(engine_files, known, walk.digests, error);
    check.contents_s = since(walk_t0) - check.walk_s;
    if (!walked) {
        error = remap_path(std::move(error), project, given);
        return false;
    }
    std::string testing_line;
    const std::string engine_key = engine_key_of(tc, engine_files, walk.digests, testing_line);
    const std::string game_stamp = stamp_of(engine_key, role, walk.game, walk.game_absent, walk.digests);
    const std::string tests_stamp = tests ? stamp_of(engine_key + testing_line, role, walk.in.files, walk.in.absent, walk.digests) : std::string();
    const std::string game_kept = stamp_of(engine_key, role, without_outputs(walk.game), walk.game_absent, walk.digests);
    const std::string tests_kept = tests ? stamp_of(engine_key + testing_line, role, without_outputs(walk.in.files), walk.in.absent, walk.digests) : std::string();
    const std::string compared = compared_of(walk.in, walk.game.size(), walk.game_projects), tests_compared = compared_of(walk.in, walk.in.files.size(), walk.in.projects.size());
    const std::string why = stamp_why_of(walk);
    const bool trusted = why.empty();
    const std::string always = walk.in.always_why;
    if (!trusted || !always.empty()) core::emit(core::Severity::Info, "scripting", "the C# of " + given + " compiles every time: " + remap_path(trusted ? always : why, project, given));
    // a package's tests and the editor code keep their stamp and compile lists in a folder of their own, so no target's build changes another's
    const std::string target_dir = package_tests ? platform::join(cache, "package-tests/" + build.package) : editor ? platform::join(cache, "editor") : cache;
    if (!platform::create_directories(target_dir)) { error = "cannot create " + remap_path(target_dir, project, given); return false; }
    const std::string lists_dir = platform::join(target_dir, "compile" + suffix);
    const std::string game_stamp_file = platform::join(cache, "game" + suffix + ".stamp"), tests_stamp_file = platform::join(target_dir, "tests" + suffix + ".stamp");
    // a stamp names the assembly it was written with and every file the last compile was given: either changed since compiles again,
    // what the walk does not see (a file a project names in a dot folder, the tests' own) included, without starting MSBuild
    const auto content_of = [&](const std::string& assembly) { const Digest* d = known.of(assembly); return d != nullptr ? d->content : std::string("missing"); };
    const auto bound = [&](const std::string& stamp, const std::string& assembly) { return stamp + " " + content_of(assembly) + " " + lists_digest(lists_dir, project, known) + "\n"; };
    const auto current = [&] {
        if (build.force || !trusted || !always.empty()) return false;
        struct Lap { double& to; core::Nanoseconds t0 = core::now(); ~Lap() { to += static_cast<double>(core::now() - t0) / 1e9; } } lap{check.lists_s};
        if (alone) return platform::exists(result.test_assembly) && stamp_matches(tests_stamp_file, bound(tests_stamp, result.test_assembly));
        if (tests) return platform::exists(result.test_assembly) && platform::exists(result.assembly) && stamp_matches(tests_stamp_file, bound(tests_stamp, result.test_assembly)) &&
                                stamp_matches(game_stamp_file, bound(game_stamp, result.assembly));
        return platform::exists(result.assembly) && stamp_matches(game_stamp_file, bound(game_stamp, result.assembly));
    };
    // for the Inspector's way to a component's source; a package's tests and a server's code are not what it shows
    const auto note_components = [&](bool missing_only) {
        if (alone || build.server || !build.development || (missing_only && platform::exists(platform::join(cache, "components.txt")))) return;
        if (std::string why_not; !jage::scripting::write_component_sources(project, lists_dir, why_not))
            core::emit(core::Severity::Warning, "scripting", "the Inspector finds no component source of " + given + ": " + remap_path(std::move(why_not), project, given));
    };
    const auto reused = [&] {
        note_components(true);
        result.inputs = tests ? tests_stamp : game_stamp;
        result.content = content_of(built_assembly);
        const std::string beside = assembly_sources(built_assembly);
        result.sources = is_sources_hash(beside) ? beside : std::string();
        if (result.sources.empty()) result.sources_why = beside_value(built_assembly, "why");
        if (const std::string server = beside_value(built_assembly, "server"); is_sources_hash(server) || server == "untrusted") result.server_sources = server;
        const std::string sources_text = result.sources.empty() ? beside : result.sources;
        core::emit(core::Severity::Info, "scripting", "the C# of " + given + " (" + role + ") is current: inputs " + result.inputs + " over " + (tests ? tests_compared : compared) +
                                                          " match the stamp, sources " + sources_text + ", assembly content " + result.content);
        return true;
    };
    if (current()) return reused();

    // one compiler per project at a time: a second run waits and finds the first one's result
    platform::FileLock lock;
    const std::string lock_file = platform::join(cache, "build.lock");
    const std::string given_lock_file = platform::join(given_cache, "build.lock");
    bool busy = false;
    const core::Nanoseconds lock_t0 = core::now();
    for (int waited_ms = 0; !locked && !lock.acquire(lock_file, &busy); waited_ms += 100) {
        if (!busy || waited_ms >= 300000) { error = busy ? "another build of this project's C# holds " + given_lock_file + " for over five minutes" : "cannot lock " + given_lock_file; return false; }
        if (waited_ms == 0 && build.step) build.step("waiting for another build of the game's code");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    check.lock_s = since(lock_t0);
    if (current()) return reused();
    if (build.step) build.step(editor ? "compiling the editor code" : "compiling the game's code");

    const std::string csproj = tests ? platform::join(tests_dir, tests_csproj) : platform::join(code_dir, game_csproj);
    const std::string given_csproj = tests ? platform::join(given_tests_dir, tests_csproj) : platform::join(given_code_dir, game_csproj);
    platform::ProcessResult pr;
    clear_compile_lists(lists_dir);
    if (!platform::create_directories(lists_dir) || !platform::write_text(platform::join(lists_dir, kListsRootFile), project + "\n")) { error = "cannot write " + remap_path(platform::join(lists_dir, kListsRootFile), project, given); return false; }
    // each project whose own inputs changed by content gets a key newer than its outputs, so CoreCompile runs for a source restored with an older time
    // the editor code shares the game's keys: with its own the game would compile once more
    const std::string keys_dir = platform::join(editor ? cache : target_dir, "keys" + suffix);
    if (!write_keys(keys_dir, project_keys(walk.in, walk.game_projects, std::string(kStampVersion) + "\n" + role + "\n" + engine_key, testing_line, walk.digests), build.force, error)) {
        error = remap_path(std::move(error), project, given);
        return false;
    }
    std::vector<std::string> args = {"build", csproj, "-c", std::string(configuration(build.debug)), "-v:minimal", "-nodeReuse:false", "-p:UseSharedCompilation=false", "-p:JageBuildRoot=" + cache, "-p:JageCompileInputsDir=" + lists_dir,
                                     "-p:JageCompileKeysDir=" + keys_dir, "-p:JageProjectRoot=" + platform::normalize(project)};
    if (framework_enabled(project)) args.emplace_back("-p:JageFramework=true");
    add_role(build, args);
    if (const DotnetCallTemp temp; !run_dotnet(tc, cache, args, project, temp, pr)) { error = "cannot start " + tc.dotnet; return false; }
    result.log = pr.stdout_text + pr.stderr_text;
    result.built = true;
    result.seconds = static_cast<double>(core::now() - t0) / 1e9;
    if (pr.exit_code != 0) { error = "the project's C# did not compile (" + given_csproj + "):" + remap_path(diagnostics_of(result.log), project, given); return false; }
    emit_analyzer_warnings(result.log, project, given, result.notes);
    for (const std::string& a : {result.assembly, result.test_assembly})
        if (!a.empty() && !platform::exists(a)) { error = "the build wrote no " + a + ": the project file must keep the engine's output paths (Directory.Build.props)"; return false; }
    note_components(false);
    bool split = false;
    if (!role_references(project, lists_dir, build.server, split, error)) { error = remap_path(std::move(error), project, given); return false; }
    // the inputs as they are now: an edit while the compiler ran leaves no hash bound to what it read
    Kept kept{project, game_root, tests ? platform::join(tests_dir, tests_csproj) : std::string(), engine_key, testing_line, role, game_kept, tests_kept, engine_files};
    std::string after_error;
    const bool still = inputs_still(kept, known, after_error);
    std::string sources, sources_why = walk.sources_why;
    if (!still) sources_why = "an input of " + given_csproj + " changed while it compiled" + (after_error.empty() ? std::string() : " (" + remap_path(after_error, project, given) + ")");
    if (sources_why.empty() && !compiled_sources(tc, project, platform::join(cache, "packages"), lists_dir, alone ? csproj : game_root, sources, sources_why)) sources.clear();
    const std::string sources_text = sources.empty() ? "untrusted (" + remap_path(sources_why, project, given) + ")" : sources;
    const bool stamped = trusted && still;
    result.content = content_of(built_assembly);
    core::emit(core::Severity::Info, "scripting", "compiled " + given_csproj + " in " + std::to_string(result.seconds) + " s: inputs " + (stamped ? (tests ? tests_stamp : game_stamp) : std::string("untrusted")) +
                                                      ", sources " + sources_text + ", assembly content " + result.content);
    if (build.server && split && !package_tests) {
        // Only the client's own compile lists describe its complete set of references.
        CodeBuild client;
        client.project = build.project;
        client.development = build.development;
        client.debug = build.debug;
        CodeResult c;
        if (!build_role(client, c, error, true)) {
            error = "the server needs its tree's client code, and the client build of " + given + " failed: " + error;
            return false;
        }
        for (std::string& note : c.notes)
            if (std::find(result.notes.begin(), result.notes.end(), note) == result.notes.end()) result.notes.push_back(std::move(note));
        std::string still_error, split_why;
        if (!inputs_still(kept, known, still_error)) split_why = "an input of " + given + " changed between the server's compile and its client's" + (still_error.empty() ? std::string() : " (" + remap_path(still_error, project, given) + ")");
        else if (c.sources.empty()) split_why = "its client build's code is untrusted: " + c.sources_why;
        const std::string code = split_why.empty() ? c.sources : std::string();
        const bool split_stamped = stamped && split_why.empty();
        result.server_sources = sources.empty() ? "untrusted" : sources;
        // the final .inputs before the stamps: a stamp never vouches for another file
        if (!write_inputs_beside(build.debug, result.assembly, split_stamped ? game_stamp : std::string(), code, split_why, error, result.server_sources)) return false;
        if (tests && !write_inputs_beside(build.debug, result.test_assembly, split_stamped ? tests_stamp : std::string(), code, split_why, error, result.server_sources)) return false;
        if (split_stamped && (!platform::write_text(game_stamp_file, bound(game_stamp, result.assembly)) || (tests && !platform::write_text(tests_stamp_file, bound(tests_stamp, result.test_assembly))))) {
            error = "cannot write the stamp into " + given_cache;
            return false;
        }
        result.inputs = !split_stamped ? std::string() : tests ? tests_stamp : game_stamp;
        result.sources = code;
        result.sources_why = split_why;
        core::emit(core::Severity::Info, "scripting", "the server of " + given + " sends its client's code " + (code.empty() ? "untrusted (" + split_why + ")" : code) + "; its own sources " + result.server_sources);
        return true;
    }
    result.sources = sources;
    result.inputs = stamped ? game_stamp : std::string();
    result.sources_why = remap_path(std::move(sources_why), project, given);
    // the .inputs before the stamps: a reuse that finds a stamp finds the hashes of the same build
    if (!alone && !write_inputs_beside(build.debug, result.assembly, result.inputs, sources, result.sources_why, error)) return false;
    if (tests && !write_inputs_beside(build.debug, result.test_assembly, stamped ? tests_stamp : std::string(), sources, result.sources_why, error)) return false;
    if (stamped && ((!alone && !platform::write_text(game_stamp_file, bound(game_stamp, result.assembly))) ||
                    (tests && !platform::write_text(tests_stamp_file, bound(tests_stamp, result.test_assembly))))) {
        error = "cannot write the stamp into " + given_cache;
        return false;
    }
    if (tests) result.inputs = stamped ? tests_stamp : std::string();
    return true;
}
}  // namespace

std::string assembly_content_hash(std::string_view path) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) return "missing";
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(core::xxh64(bytes.data(), bytes.size())));
    return text;
}

namespace {
// a line `<word> <value>` of an assembly's .inputs file
std::string beside_value(std::string_view path, std::string_view word) {
    std::string text;
    if (!platform::read_text(std::string(path) + ".inputs", text)) return "unknown";
    const std::string key = std::string(word) + " ";
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        if (text.compare(at, key.size(), key) == 0) return text.substr(at + key.size(), end - at - key.size());
        at = end + 1;
    }
    return "unknown";
}
}  // namespace

std::string assembly_inputs(std::string_view path) { return beside_value(path, "inputs"); }
std::string assembly_sources(std::string_view path) { return beside_value(path, "sources"); }
bool assembly_is_debug(std::string_view path) { return beside_value(path, "code") == "debug"; }
std::string assembly_sources_why(std::string_view path) { return assembly_sources(path) == "untrusted" ? beside_value(path, "why") : std::string(); }

bool sources_hash(std::string_view project, std::string& hash, std::string& why) {
    hash.clear();
    const std::string given = absolute_as_used(project);
    const std::string root = resolved(project);
    std::string csproj, error;
    if (!find_project_file(platform::join(root, kCodeFolder), csproj, error) || csproj.empty()) {
        why = error.empty() ? "the project has no project file in " + std::string(kCodeFolder) + "/" : remap_path(std::move(error), root, given);
        return false;
    }
    // an input the walk cannot follow is untrusted before any build; a project that names its assemblies runs them as they are
    Walk walk;
    FileDigests known(platform::join(root, std::string("cache/code/") + kDigestsFile));
    if (!walk_build(root, platform::join(platform::join(root, kCodeFolder), csproj), std::string(), known, walk, error)) { why = remap_path(std::move(error), root, given); return false; }
    if (!walk.sources_why.empty()) { why = remap_path(walk.sources_why, root, given); return false; }
    if (names_assemblies(root)) {
        hash = walk.sources;
        return true;
    }
    // else what the compiler of its build was given: the stamped client build, reused when it is current
    CodeBuild build;
    build.project = given;
    CodeResult result;
    if (!build_project_code(build, result, error)) { why = error; return false; }
    if (result.sources.empty()) { why = result.sources_why; return false; }
    hash = result.sources;
    return true;
}

bool project_inputs(std::string_view project, ProjectInputs& out, std::string& error) {
    out = ProjectInputs{};
    const std::string given = absolute_as_used(project);
    const std::string root = resolved(project);
    std::string csproj;
    if (!find_project_file(platform::join(root, kCodeFolder), csproj, error) || csproj.empty()) {
        error = error.empty() ? "the project has no project file in " + std::string(kCodeFolder) + "/" : remap_path(std::move(error), root, given);
        return false;
    }
    Toolchain tc;
    if (!hash_toolchain(tc, error)) return false;
    Walk walk;
    FileDigests known;
    const std::vector<Input> engine_files = engine_inputs(tc, Beside::None, framework_enabled(root));
    if (!walk_build(root, platform::join(platform::join(root, kCodeFolder), csproj), std::string(), known, walk, error) || !digest_files(engine_files, known, walk.digests, error)) {
        error = remap_path(std::move(error), root, given);
        return false;
    }
    for (const Input& f : walk.game) out.names.push_back(f.name);
    // the stamp's own: what a client build of this host records as its inputs, and why it compiles every time
    std::string testing;
    out.why = remap_path(stamp_why_of(walk), root, given);
    if (out.why.empty()) out.value = stamp_of(engine_key_of(tc, engine_files, walk.digests, testing), role_of(CodeBuild{}), walk.game, walk.game_absent, walk.digests);
    return true;
}

bool sources_of_lists(std::string_view project, std::string_view lists_dir, std::string& hash, std::string& why) {
    hash.clear();
    const std::string given = absolute_as_used(project);
    const std::string root = resolved(project);
    std::string csproj, error;
    Toolchain tc;
    if (!find_project_file(platform::join(root, kCodeFolder), csproj, error) || csproj.empty() || !hash_toolchain(tc, error)) {
        why = error.empty() ? "the project has no project file in " + std::string(kCodeFolder) + "/" : remap_path(std::move(error), root, given);
        return false;
    }
    if (compiled_sources(tc, root, platform::join(root, "cache/code/packages"), std::string(lists_dir), platform::join(platform::join(root, kCodeFolder), csproj), hash, why)) return true;
    hash.clear();
    why = remap_path(std::move(why), root, given);
    return false;
}

namespace {
struct CodeState {
    std::mutex mutex;
    RunningCode code;
    bool set = false;
};
CodeState& code_state() {
    static CodeState* state = new CodeState();
    return *state;
}
std::atomic<std::uint64_t> g_running_code{0};
}  // namespace

std::uint64_t code_of_sources(std::string_view sources) noexcept {
    if (sources.size() != 64) return 0;
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const char c = sources[i];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return 0;
        if (i < 16) v = v << 4 | static_cast<std::uint64_t>(d);
    }
    return v;
}

namespace {
// the client's and the server's build of the other configuration, by the output folder `assembly` lies in
std::array<std::uint64_t, 2> other_builds(std::string_view assembly, bool debug) {
    constexpr std::string_view kOut = "/csharp/out";
    const std::string path = platform::normalize(assembly), own = "/" + std::string(configuration(debug)) + "/net10.0/";
    const std::size_t out = path.rfind(kOut), project = out == std::string::npos ? out : path.find('/', out + kOut.size()), folder = project == std::string::npos ? project : path.find(own, project);
    if (folder == std::string::npos) return {};
    const auto value = [&](const std::string& role) {
        return code_of_sources(assembly_sources(path.substr(0, out + kOut.size()) + role + std::string(debug ? std::string_view() : kDebugSuffix) + path.substr(project, folder - project) + "/" +
                                                std::string(configuration(!debug)) + "/net10.0/" + path.substr(folder + own.size())));
    };
    return {value({}), value("-server-" + host_os())};
}
void take_code(CodeState& s, std::string_view sources, std::string_view detail, std::string_view origin) {
    s.set = true;
    s.code.value = code_of_sources(sources);
    s.code.kind = sources.empty() ? CodeKind::None : s.code.value != 0 ? CodeKind::Hash : sources == "untrusted" ? CodeKind::Untrusted : CodeKind::Unknown;
    s.code.detail = std::string(detail);
    s.code.origin = std::string(origin);
    s.code.debug = !origin.empty() && assembly_is_debug(origin);
    s.code.other = origin.empty() ? std::array<std::uint64_t, 2>{} : other_builds(origin, s.code.debug);
    g_running_code.store(s.code.value, std::memory_order_release);
}
}  // namespace

bool set_running_code(std::string_view sources, std::string_view detail, std::string_view origin) {
    CodeState& s = code_state();
    const std::lock_guard lock(s.mutex);
    if (s.set) return false;
    take_code(s, sources, detail, origin);
    return true;
}

bool reload_running_code(std::string_view origin, std::string_view sources, std::string_view detail) {
    CodeState& s = code_state();
    const std::lock_guard lock(s.mutex);
    if (!s.set || origin.empty() || s.code.origin != origin) return false;
    take_code(s, sources, detail, origin);
    return true;
}

RunningCode running_code() {
    CodeState& s = code_state();
    const std::lock_guard lock(s.mutex);
    return s.code;
}

std::uint64_t running_code_value() noexcept { return g_running_code.load(std::memory_order_acquire); }

void clear_running_code() noexcept {
    CodeState& s = code_state();
    const std::lock_guard lock(s.mutex);
    s.set = false;
    s.code = RunningCode{};
    g_running_code.store(0, std::memory_order_release);
}

std::string find_built_project_assembly(std::string_view project, bool debug) {
    const std::string given = absolute_as_used(project);
    const std::string root = resolved(project);
    if (!platform::exists(platform::join(root, "project.json"))) return {};
    const std::string code_dir = platform::join(root, kCodeFolder);
    if (!platform::is_directory(code_dir)) return {};
    std::string csproj, err;
    if (!find_project_file(code_dir, csproj, err)) return {};
    if (csproj.empty()) csproj = assembly_name(root) + ".csproj";
    const std::string out = platform::join(platform::join(given, "cache/code"),
        "csharp/out" + std::string(debug ? kDebugSuffix : std::string_view()) + "/" + stem(csproj) + "/" + std::string(configuration(debug)) + "/net10.0/" + project_assembly(platform::join(code_dir, csproj)) + ".dll");
    return platform::exists(out) ? out : std::string();
}

std::string find_built_editor_assembly(std::string_view project, bool debug) {
    const std::string game = find_built_project_assembly(project, debug), editor_dir = platform::join(project, kEditorFolder);
    std::string csproj, ignored;
    if (game.empty() || !project_has_editor_code(project) || !find_project_file(editor_dir, csproj, ignored) || csproj.empty()) return {};
    const std::string folder = platform::join(project, "cache/code/csharp/out" + std::string(debug ? kDebugSuffix : std::string_view()) + "/" + stem(csproj) + "/" + std::string(configuration(debug)) + "/net10.0");
    const std::string assembly = platform::join(folder, project_assembly(platform::join(editor_dir, csproj)) + ".dll");
    // the game beside it is the one it was compiled against: an older one has other types than the game's own
    std::vector<std::uint8_t> own, beside;
    platform::FileInfo a, b;
    const std::string copy = platform::join(folder, platform::file_name(game));
    if (!platform::exists(assembly) || !platform::stat(game, a) || !platform::stat(copy, b) || a.size != b.size) return {};
    if (a.modified_ns != b.modified_ns && (!platform::read_file(game, own) || !platform::read_file(copy, beside) || own != beside)) return {};
    return assembly;
}

std::string code_solution(std::string_view project) {
    std::string file = solution_file(std::string(project));
    return platform::exists(file) ? file : std::string();
}

bool project_names_assemblies(std::string_view project) { return names_assemblies(std::string(project)); }

bool read_code_choice(std::string_view word, bool& debug, std::string& error) {
    if (word != "release" && word != "debug") {
        error = "--code takes release or debug" + (word.empty() ? std::string() : ", not " + std::string(word));
        return false;
    }
    debug = word == "debug";
    return true;
}

bool project_code_assembly(std::string_view project, std::string& assembly, std::string& error, bool server, std::string_view target_os, bool development, bool debug) {
    assembly.clear();
    if (!project_has_code(project)) return true;
    // a project that names its assemblies itself (project.json, player.assemblies) is run as it says
    if (project_names_assemblies(project)) return true;
    CodeBuild build;
    build.project = std::string(project);
    build.server = server;
    build.development = development;
    build.debug = debug;
    build.target_os = std::string(target_os);
    CodeResult result;
    if (!build_project_code(build, result, error)) return false;
    assembly = result.assembly;
    return true;
}

const std::string* ProjectXmlEvent::attribute(std::string_view key) const noexcept {
    for (const auto& [k, v] : attributes) if (k == key) return &v;
    return nullptr;
}

const std::string* ProjectXmlEvent::attribute_ci(std::string_view key) const noexcept {
    for (const auto& [k, v] : attributes) if (same_name(k, key)) return &v;
    return nullptr;
}

bool read_project_xml(const std::string& text, std::vector<ProjectXmlEvent>& out, std::string& why) {
    return read_xml(text, out, why);
}

std::vector<std::string> msbuild_files_above(std::string_view dir) {
    std::vector<std::string> found;
    const std::string start = platform::normalize_as_used(std::string(dir));
    for (const char* f : {"Directory.Build.props", "Directory.Build.targets", "Directory.Packages.props", "Directory.Build.rsp"}) {
        for (std::string d = start; !d.empty();) {
            if (const std::string candidate = platform::join(d, f); platform::exists(candidate)) {
                found.push_back(candidate);
                break;
            }
            const std::string up(platform::parent_path(d));
            if (up == d) break;
            d = up;
        }
    }
    return found;
}

}  // namespace jage::scripting
