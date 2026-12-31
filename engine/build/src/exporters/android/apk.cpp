// An Android client as an APK without Gradle: manifest, theme, icon, the Java shell, the zip, zipalign and apksigner (manual 28, "Android").
#include "jage/build/android.hpp"

#include <algorithm>
#include <cstdio>
#include <array>
#include <map>
#include <tuple>

#include "jage/assets/app_icon.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::detail {
extern const char kAndroidShellSource[];
extern const char kAndroidAdminSource[];
extern const char kAndroidBootSource[];
extern const char kAndroidAdminXml[];
extern const char kAndroidSpeechSource[];
extern const char kAndroidShareSource[];
extern const char kAndroidShareProviderSource[];
extern const char kAndroidHapticsSource[];
extern const char kAndroidCallbackSource[];
}

namespace jage::build::android {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kJavaKeywords[] = {"abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class", "const", "continue", "default", "do", "double", "else", "enum",
                                              "extends", "false", "final", "finally", "float", "for", "goto", "if", "implements", "import", "instanceof", "int", "interface", "long", "native",
                                              "new", "null", "package", "private", "protected", "public", "return", "short", "static", "strictfp", "super", "switch", "synchronized", "this",
                                              "throw", "throws", "transient", "true", "try", "void", "volatile", "while", "_"};
struct Density { std::string_view folder; std::uint32_t size; };
constexpr Density kDensities[] = {{"mipmap-mdpi", 48}, {"mipmap-hdpi", 72}, {"mipmap-xhdpi", 96}, {"mipmap-xxhdpi", 144}, {"mipmap-xxxhdpi", 192}};
// developer.android.com/develop/ui/compose/system/icon_design_adaptive: a layer is 108 dp square, so 108 pixels at mdpi (160 dpi) and 4 times that at xxxhdpi
constexpr Density kLayerDensities[] = {{"mipmap-mdpi", 108}, {"mipmap-hdpi", 162}, {"mipmap-xhdpi", 216}, {"mipmap-xxhdpi", 324}, {"mipmap-xxxhdpi", 432}};
constexpr std::string_view kAdaptiveIconFolder = "mipmap-anydpi-v26";  // the folder of an adaptive icon's XML: from API 26 it is the launcher icon
constexpr std::string_view kHardwareAccelerated = "android:hardwareAccelerated";
constexpr std::string_view kConfigChanges = "orientation|screenSize|screenLayout|smallestScreenSize|keyboard|keyboardHidden|navigation|density|uiMode";

bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool digit(char c) { return c >= '0' && c <= '9'; }

std::string xml(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else if (c == '\'') out += "&apos;";
        else out.push_back(c);
    }
    return out;
}

std::uint64_t dex_number(std::string_view name);

int rank(std::string_view name) {
    if (name == "AndroidManifest.xml") return 0;
    if (dex_number(name) != 0) return 1;
    if (name == "resources.arsc") return 2;
    if (name.starts_with("res/")) return 3;
    if (name.starts_with("lib/")) return 4;
    if (name.starts_with("assets/")) return 5;
    return 6;
}

std::string exe(std::string_view name) { return host_platform() == "windows" ? std::string(name) + ".exe" : std::string(name); }

// The last lines a failed tool wrote, for the error; a tool never sees a password on its command line.
std::string tail(const platform::ProcessResult& r) {
    std::string text = r.stderr_text.empty() ? r.stdout_text : r.stderr_text;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.size() > 2000) text = "..." + text.substr(text.size() - 2000);
    return text;
}

bool run(std::string_view what, const Tools& t, const std::string& program, const std::vector<std::string>& args, std::string& error) {
    std::vector<std::string_view> views(args.begin(), args.end());
    platform::ProcessResult r;
    if (!platform::run_tied(platform::ProgramClass::Toolchain, program, views, r, {}, t.environment)) { error = std::string(what) + " (" + program + ") does not start"; return false; }
    if (r.exit_code != 0) {
        const std::string last = tail(r);
        error = std::string(what) + " failed with exit code " + std::to_string(r.exit_code) + (last.empty() ? std::string() : ":\n" + last);
        return false;
    }
    return true;
}

bool read_bytes(const std::string& path, std::vector<std::uint8_t>& out, std::string& error) {
    if (platform::read_file(path, out)) return true;
    error = "cannot read " + path;
    return false;
}

bool write_text(const std::string& path, const std::string& text, std::string& error) {
    if (platform::create_directories(std::string(platform::parent_path(path))) && platform::write_text(path, text)) return true;
    error = "cannot write " + path;
    return false;
}

bool files_below(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : entries) {
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (!f.directory) out.push_back(r);
        else if (!files_below(platform::join(dir, f.name), r, out, error)) return false;
    }
    return true;
}

// aapt2 compile of a resource folder through a zip of it as res/..., so the compiled files name res/<file> as their source, no path of this machine
bool compile_resources(const Tools& t, const std::string& dir, const std::string& flats, bool crunch, std::string& error) {
    std::vector<std::string> names;
    if (!files_below(dir, "", names, error)) return false;
    std::sort(names.begin(), names.end());
    std::vector<ZipEntry> entries;
    for (const std::string& n : names) {
        // what aapt2's folder scan leaves out: hidden files and editor backups
        if (n.starts_with('.') || n.find("/.") != std::string::npos || n.ends_with('~')) continue;
        ZipEntry e{"res/" + n, {}, false};
        if (!read_bytes(platform::join(dir, n), e.data, error)) return false;
        entries.push_back(std::move(e));
    }
    std::vector<std::uint8_t> zip;
    const std::string source = flats + ".src.zip";
    if (!write_zip(entries, zip, error)) return false;
    if (!platform::write_file(source, zip)) { error = "cannot write " + source; return false; }
    std::vector<std::string> args = {"compile"};
    if (!crunch) args.emplace_back("--no-crunch");
    args.insert(args.end(), {"--zip", source, "-o", flats});
    const bool ok = run("aapt2 compile", t, t.aapt2, args, error);
    (void)platform::remove_file(source);
    return ok;
}

// classes.dex is 1, classes<N>.dex is N (N from 2), any other name 0
std::uint64_t dex_number(std::string_view name) {
    if (!name.starts_with("classes") || !name.ends_with(".dex")) return 0;
    const std::string_view digits = name.substr(7, name.size() - 11);
    if (digits.empty()) return 1;
    if (digits.size() > 9 || digits[0] == '0' || !std::all_of(digits.begin(), digits.end(), digit)) return 0;
    std::uint64_t n = 0;
    for (const char c : digits) n = n * 10 + static_cast<std::uint64_t>(c - '0');
    return n >= 2 ? n : 0;
}

constexpr std::string_view kShellPackage = "io.jage.shell";
constexpr std::string_view kJavaKeys[] = {"sources", "libraries", "resources", "manifest_top", "manifest_application", "manifest_activity", "activity_attributes"};
constexpr std::string_view kJavaKeyList = "sources, libraries, resources, manifest_top, manifest_application, manifest_activity, activity_attributes";
constexpr std::string_view kShellActivityAttributes[] = {"android:name", "android:exported", "android:launchMode", "android:configChanges", "android:screenOrientation"};
constexpr std::string_view kEngineValues[] = {"name=\"JageTheme\"", "name=\"jage_background\"", "name=\"ic_launcher_background\""};
constexpr std::string_view kEngineResources[] = {"ic_launcher", "ic_launcher_foreground", "ic_launcher_background", "ic_launcher_monochrome"};

std::string text_of(const Value& v) { return v.type() == Type::String ? v.as_string() : std::string("a value that is no path"); }

// whose android_java is read: its key in the errors and the folder its paths stay inside
struct Owner {
    std::string key, noun;
    std::string at(std::string_view k) const { return key + "." + std::string(k); }
};
Owner project_owner() { return {"player.android_java", "project"}; }

// a path of android_java inside the owner's folder with no link on the way, checked as player.native_libraries is
bool java_path(const Owner& o, const std::string& root, std::string_view key, const Value& v, bool folder, std::string& rel, std::string& error) {
    const std::string where = o.at(key) + " names " + text_of(v);
    std::string why;
    if (v.type() != Type::String || !platform::fold_relative(v.as_string(), rel, why)) { error = where + ", not a path inside the " + o.noun; return false; }
    for (std::size_t at = rel.find('/');; at = rel.find('/', at + 1)) {
        if (platform::is_link(platform::join(root, rel.substr(0, at)))) { error = where + ", which passes through a link: name the " + o.noun + "'s own " + (folder ? "folder" : "file"); return false; }
        if (at == std::string::npos) break;
    }
    const std::string full = platform::join(root, rel);
    if (folder ? !platform::is_directory(full) : (!platform::exists(full) || platform::is_directory(full))) { error = where + ", which is no " + (folder ? "folder" : "file") + " of the " + o.noun; return false; }
    return true;
}

// every file below a project folder, relative to it; a link inside is refused, it could name any file of the machine
bool project_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& link) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { link.clear(); return false; }
    for (const platform::FileInfo& f : entries) {
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (f.link || platform::is_link(platform::join(dir, f.name))) { link = r; return false; }
        if (f.directory) {
            if (!project_files(platform::join(dir, f.name), r, out, link)) return false;
        } else {
            out.push_back(r);
        }
    }
    return true;
}

bool folder_files(const Owner& o, const std::string& root, std::string_view key, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::string link;
    if (project_files(platform::join(root, rel), "", out, link)) return true;
    error = link.empty() ? "cannot list " + platform::join(root, rel)
                         : o.at(key) + ": " + rel + "/" + link + " is a link, which could name any file of the machine: keep the " + o.noun + "'s own files there";
    return false;
}

void replace_all(std::string& text, std::string_view from, std::string_view to) {
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
}

// a manifest fragment: elements only, none the engine writes itself, no class of the shell, ${applicationId} as the package
bool read_fragment(const Owner& o, const std::string& root, const Value& java, std::string_view key, std::string_view package, std::string& text, std::string& path, std::string& error) {
    const Value* v = java.find(key);
    if (v == nullptr || v->is_null()) return true;
    if (!java_path(o, root, key, *v, false, path, error)) return false;
    if (!platform::read_text(platform::join(root, path), text)) { error = "cannot read " + platform::join(root, path); return false; }
    const bool activity = key == "manifest_activity";
    const std::string where = o.at(key) + ": " + path;
    for (const std::string_view element : {"<manifest", "<application", "</application", "<uses-sdk"})
        if (text.find(element) != std::string::npos) { error = where + " holds " + std::string(element) + ", which the engine writes: a fragment holds the elements " + (activity ? "inside the shell's activity" : key == "manifest_top" ? "before the application" : "inside the application"); return false; }
    if (activity)
        for (const std::string_view element : {"<activity", "</activity", "android.app.lib_name"})
            if (text.find(element) != std::string::npos) { error = where + " holds " + std::string(element) + ", which the shell's activity cannot take: it holds meta-data, property and intent-filter elements"; return false; }
    if (text.find(std::string(kShellPackage) + ".") != std::string::npos) { error = where + " names a class of the engine's shell (" + std::string(kShellPackage) + "), which the engine declares itself"; return false; }
    replace_all(text, "${applicationId}", package);
    if (!text.empty() && text.back() != '\n') text.push_back('\n');
    return true;
}

}  // namespace

std::string java_package(std::string_view s) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; };
    // the index after a comment that starts at at, else at
    const auto past_comment = [s](std::size_t at) {
        if (s.substr(at, 2) == "//") return std::min(s.find('\n', at), s.size());
        if (s.substr(at, 2) != "/*") return at;
        const std::size_t end = s.find("*/", at + 2);
        return end == std::string_view::npos ? s.size() : end + 2;
    };
    std::size_t at = s.starts_with("\xEF\xBB\xBF") ? 3 : 0;
    // the first token after white space and comments
    while (at < s.size()) {
        if (const std::size_t next = past_comment(at); next != at) at = next;
        else if (space(s[at])) ++at;
        else break;
    }
    if (s.substr(at, 7) != "package" || at + 7 >= s.size() || letter(s[at + 7]) || digit(s[at + 7]) || s[at + 7] == '_') return {};
    std::string out;
    // the name up to ';' without white space and comments, which Java allows between its parts
    for (at += 7; at < s.size() && s[at] != ';';) {
        if (const std::size_t next = past_comment(at); next != at) at = next;
        else {
            if (!space(s[at])) out.push_back(s[at]);
            ++at;
        }
    }
    return out;
}

namespace {

bool read_java(const Owner& o, const Value* java, std::string_view root_view, std::string_view package, ProjectJava& out, std::string& error) {
    if (java == nullptr || java->is_null()) return true;
    if (java->type() != Type::Object) { error = o.key + " is an object of " + std::string(kJavaKeyList); return false; }
    for (const auto& [key, value] : java->as_object())
        if (std::find(std::begin(kJavaKeys), std::end(kJavaKeys), key) == std::end(kJavaKeys)) { error = o.at(key) + " is no key of it: " + std::string(kJavaKeyList); return false; }
    const std::string root(root_view);
    const auto list = [&](std::string_view key) -> const std::vector<Value>* {
        static const std::vector<Value> none;
        const Value* v = java->find(key);
        if (v == nullptr || v->is_null()) return &none;
        if (v->type() == Type::Array) return &v->as_array();
        error = o.at(key) + " is a list of paths inside the " + o.noun;
        return nullptr;
    };
    // the sources: every .java below each folder, by its path in the owner
    const std::vector<Value>* sources = list("sources");
    if (sources == nullptr) return false;
    for (const Value& v : *sources) {
        std::string rel;
        if (!java_path(o, root, "sources", v, true, rel, error)) return false;
        std::vector<std::string> files;
        if (!folder_files(o, root, "sources", rel, files, error)) return false;
        std::size_t found = 0;
        for (const std::string& f : files) {
            if (!f.ends_with(".java")) continue;
            const std::string path = rel + "/" + f;
            if (std::find(out.sources.begin(), out.sources.end(), path) != out.sources.end()) { error = o.at("sources") + " names " + path + " twice"; return false; }
            out.sources.push_back(path);
            ++found;
        }
        if (found == 0) { error = o.at("sources") + " names " + rel + ", which holds no .java file"; return false; }
    }
    std::sort(out.sources.begin(), out.sources.end());
    for (const std::string& path : out.sources) {
        std::string text;
        if (!platform::read_text(platform::join(root, path), text)) { error = "cannot read " + platform::join(root, path); return false; }
        const std::string declared = java_package(text);
        if (declared == kShellPackage || declared.starts_with(std::string(kShellPackage) + "."))
            { error = o.at("sources") + ": " + path + " is in the package " + declared + ", the engine's shell: give the class a package of the " + o.noun + "'s own"; return false; }
        const std::string_view file = platform::file_name(path);
        const std::string stem(file.substr(0, file.size() - 5));
        out.classes.push_back(declared.empty() ? stem : declared + "." + stem);
    }
    // the libraries: class jars only
    const std::vector<Value>* libraries = list("libraries");
    if (libraries == nullptr) return false;
    for (const Value& v : *libraries) {
        std::string rel;
        if (!java_path(o, root, "libraries", v, false, rel, error)) return false;
        if (platform::extension(rel) == ".aar") { error = o.at("libraries") + " names " + rel + ", an Android library with its own manifest and resources, which jage build does not merge: name its classes.jar and add its manifest entries and resources to the " + o.noun + "'s own"; return false; }
        if (platform::extension(rel) != ".jar") { error = o.at("libraries") + " names " + rel + ", which is no class jar (.jar)"; return false; }
        if (std::find(out.libraries.begin(), out.libraries.end(), rel) != out.libraries.end()) { error = o.at("libraries") + " names " + rel + " twice"; return false; }
        out.libraries.push_back(rel);
    }
    std::sort(out.libraries.begin(), out.libraries.end());
    // the manifest's three fragments
    if (!read_fragment(o, root, *java, "manifest_top", package, out.manifest_top, out.manifest_top_path, error) ||
        !read_fragment(o, root, *java, "manifest_application", package, out.manifest_application, out.manifest_application_path, error) ||
        !read_fragment(o, root, *java, "manifest_activity", package, out.manifest_activity, out.manifest_activity_path, error)) return false;
    // attributes on the shell's activity, those the shell sets itself refused
    if (const Value* a = java->find("activity_attributes"); a != nullptr && !a->is_null()) {
        if (a->type() != Type::Object) { error = o.at("activity_attributes") + " is an object of android:<attribute> and its value, as {\"android:showWhenLocked\": \"true\"}"; return false; }
        for (const auto& [name, value] : a->as_object()) {
            const std::string_view local = std::string_view(name).substr(std::min<std::size_t>(8, name.size()));
            if (!name.starts_with("android:") || local.empty() || !letter(local[0]) || !std::all_of(local.begin(), local.end(), [](char c) { return letter(c) || digit(c) || c == '_'; }))
                { error = o.at("activity_attributes") + " names " + name + ", not an attribute android:<name>"; return false; }
            if (std::find(std::begin(kShellActivityAttributes), std::end(kShellActivityAttributes), name) != std::end(kShellActivityAttributes))
                { error = o.at("activity_attributes") + " names " + name + ", which the shell's activity sets itself" + (name == "android:screenOrientation" ? std::string(": set player.orientation") : std::string()); return false; }
            if (value.type() != Type::String) { error = o.at("activity_attributes") + "." + name + " is not a string, as \"true\""; return false; }
            out.activity_attributes.emplace_back(name, value.as_string());
        }
        std::sort(out.activity_attributes.begin(), out.activity_attributes.end());
    }
    // the resources: one aapt2 folder, no resource named as one of the engine's
    if (const Value* r = java->find("resources"); r != nullptr && !r->is_null()) {
        if (!java_path(o, root, "resources", *r, true, out.resources, error)) return false;
        if (!folder_files(o, root, "resources", out.resources, out.resource_files, error)) return false;
        if (out.resource_files.empty()) { error = o.at("resources") + " names " + out.resources + ", which holds no resource"; return false; }
        std::sort(out.resource_files.begin(), out.resource_files.end());
        for (const std::string& f : out.resource_files) {
            const std::string_view folder = std::string_view(f).substr(0, f.find('/'));
            const std::string_view name = platform::file_name(f);
            const std::string_view stem = name.substr(0, name.find('.'));
            std::string engine;
            if (std::find(std::begin(kEngineResources), std::end(kEngineResources), stem) != std::end(kEngineResources) || (folder.starts_with("xml") && (stem == "device_admin" || stem == "jage_backup" || stem == "jage_extraction"))) engine = std::string(stem);
            std::string text;
            if (engine.empty() && folder.starts_with("values") && platform::read_text(platform::join(platform::join(root, out.resources), f), text))
                for (const std::string_view v : kEngineValues) if (text.find(v) != std::string::npos) engine = std::string(v.substr(6, v.size() - 7));
            if (!engine.empty()) { error = o.at("resources") + ": " + out.resources + "/" + f + " names the resource " + engine + ", which the engine's APK holds itself: give it a name of the " + o.noun + "'s own"; return false; }
        }
    }
    return true;
}

}  // namespace

bool read_project_java(const Value& project_settings, std::string_view root, std::string_view package, ProjectJava& out, std::string& error) {
    out = ProjectJava{};
    const Value* player = project_settings.find("player");
    if (!read_java(project_owner(), player != nullptr ? player->find("android_java") : nullptr, root, package, out, error)) return false;
    if (!out.empty()) out.root = std::string(root);
    return true;
}

bool read_package_java(const Value& android_java, std::string_view root, std::string_view name, std::string_view package, ProjectJava& out, std::string& error) {
    out = ProjectJava{};
    out.name = std::string(name);
    out.root = std::string(root);
    return read_java({"package " + std::string(name) + " android_java", "package"}, &android_java, root, package, out, error);
}

bool valid_package(std::string_view package) {
    std::size_t parts = 0;
    std::size_t start = 0;
    while (start <= package.size()) {
        std::size_t dot = package.find('.', start);
        if (dot == std::string_view::npos) dot = package.size();
        const std::string_view part = package.substr(start, dot - start);
        if (part.empty() || !letter(part[0]) || !std::all_of(part.begin(), part.end(), [](char c) { return letter(c) || digit(c) || c == '_'; })) return false;
        if (std::find(std::begin(kJavaKeywords), std::end(kJavaKeywords), part) != std::end(kJavaKeywords)) return false;
        ++parts;
        start = dot + 1;
    }
    return parts >= 2;
}

std::string package_from_identifier(std::string_view identifier) {
    std::string out;
    std::size_t start = 0;
    while (start <= identifier.size()) {
        std::size_t dot = identifier.find('.', start);
        if (dot == std::string_view::npos) dot = identifier.size();
        std::string part;
        for (const char c : identifier.substr(start, dot - start)) part.push_back(letter(c) || digit(c) ? static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c) : '_');
        if (part.empty() || !letter(part[0])) part = "a" + part;
        if (std::find(std::begin(kJavaKeywords), std::end(kJavaKeywords), part) != std::end(kJavaKeywords)) part += "_";
        out += (out.empty() ? "" : ".") + part;
        start = dot + 1;
    }
    if (out.find('.') == std::string::npos) out = "com." + out;
    return out;
}

bool read_apk_settings(const Value& project_settings, const AppSettings& app, std::uint64_t sequence, bool development, ApkSettings& out, std::string& error) {
    out = ApkSettings{};
    const auto* framework = project_settings.find("framework");
    out.framework_backup = framework && framework->type() == Type::Bool && framework->as_bool();
    out.package = app.android_package.empty() ? package_from_identifier(app.identifier) : app.android_package;
    if (!valid_package(out.package)) { error = "the Android package " + out.package + " is no Java package name: set player.android_package"; return false; }
    out.label = app.name;
    out.version_name = app.version;
    if (sequence > 2100000000u) { error = "--sequence is the APK's versionCode, at most 2100000000"; return false; }
    out.version_code = sequence == 0 ? 1 : sequence;
    if (!app.orientation.empty()) out.orientation = app.orientation;
    out.debuggable = development;
    out.kiosk = app.android_kiosk;
    out.test_only = app.android_test_only;
    for (const auto& [key, name] : {std::pair<std::string_view, const std::string*>{"android_former_activity", &app.android_former_activity}, {"android_admin_receiver", &app.android_admin_receiver}}) {
        if (name->empty()) continue;
        if (!valid_package(*name)) { error = "player." + std::string(key) + " is " + *name + ", no full Java class name such as com.example.game.Admin"; return false; }
        if (name->starts_with(std::string(kShellPackage) + ".")) { error = "player." + std::string(key) + " names " + *name + " in the engine's shell (" + std::string(kShellPackage) + "), which the engine declares itself"; return false; }
    }
    out.former_activity = app.android_former_activity;
    if (!app.android_admin_receiver.empty()) out.admin_receiver = app.android_admin_receiver;
    if (!app.android_data_folder.empty()) out.data_folder = app.android_data_folder;
    out.keep_screen_on = app.keep_screen_on;
    out.fullscreen = app.android_fullscreen;
    out.edge_touches = app.android_edge_touches;
    out.speech = app.speech;
    out.share = app.share;
    out.haptics = app.haptics;
    out.ar = app.android_ar;
    // an adaptive icon has its foreground and its background layer, and the monochrome layer comes with both
    const bool layers = !app.android_icon_foreground.empty() || !app.android_icon_background.empty() || !app.android_icon_monochrome.empty();
    if (layers && (app.android_icon_foreground.empty() || app.android_icon_background.empty())) {
        error = std::string("player.android_icon_") + (app.android_icon_foreground.empty() ? "foreground" : "background") +
                " is not set: an adaptive icon has a foreground and a background layer, and the monochrome layer comes with both";
        return false;
    }
    // the window shows the splash's background colour until the first frame
    if (const Value* splash = project_settings.find("splash"); splash != nullptr && splash->type() == Type::Object)
        if (const Value* c = splash->find("background_color"); c != nullptr && c->type() == Type::Array && c->as_array().size() >= 3)
            for (std::size_t i = 0; i < 3; ++i) {
                const double v = std::clamp(c->as_array()[i].as_double(), 0.0, 1.0);
                out.background[i] = static_cast<std::uint8_t>(v * 255.0 + 0.5);
            }
    return true;
}

bool valid_abi(std::string_view abi) noexcept {
    return std::find(kAbis.begin(), kAbis.end(), abi) != kAbis.end();
}

bool elf_abi(std::span<const std::uint8_t> b, std::string& abi, std::string& error) {
    abi.clear();
    if (b.size() < 52 || b[0] != 0x7F || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') { error = "is not an ELF library"; return false; }
    if (b[5] != 1) { error = "is not a little-endian ELF library"; return false; }
    const auto u16 = [&](std::size_t at) { return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8); };
    const std::uint32_t type = u16(16), machine = u16(18);
    if (type != 3) { error = "is not a shared object (ELF type " + std::to_string(type) + ")"; return false; }
    if (b[4] == 2 && machine == 183) { abi = "arm64-v8a"; return true; }
    if (b[4] == 1 && machine == 40) { abi = "armeabi-v7a"; return true; }
    const std::string isa = machine == 62 ? "x86-64 (x86_64)" : machine == 3 ? "x86" : machine == 40 ? "32-bit ARM (armeabi-v7a)" : machine == 183 ? "AArch64 (arm64-v8a)" : machine == 243 ? "RISC-V (riscv64)" : "machine " + std::to_string(machine);
    error = "is built for " + isa + " (" + std::string(b[4] == 2 ? "64-bit" : b[4] == 1 ? "32-bit" : "unknown class") + "), not an Android ABI (arm64-v8a or armeabi-v7a)";
    return false;
}

bool native_libraries(const Value& project_settings, std::string_view root, std::vector<std::string>& out, std::string& error) {
    return native_libraries(project_settings, root, "arm64-v8a", out, error);
}

bool native_libraries(const Value& project_settings, std::string_view root, std::string_view abi, std::vector<std::string>& out, std::string& error) {
    bool named = false;
    return build::native_libraries(project_settings, root, abi, out, named, error);
}

std::string bionic_rid_refusal(std::string_view rid, std::string_view runtime) {
    return "the runtime at " + std::string(runtime) + " compiles C# for " + std::string(rid) + ", whose System.Security.Cryptography loads OpenSSL: Android has no libssl, so the first hash, cipher or random number "
           "would end the process. Build with this engine's Android runtimes, which compile for android-arm64 and android-arm (manual 22, \"Android\")";
}

bool check_game_library(const std::string& file, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!read_bytes(file, bytes, error)) return false;
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.find(kOpenSslAbortText) != std::string_view::npos) {
        error = file + " holds .NET's OpenSSL shim (\"" + std::string(kOpenSslAbortText) + "\"): Android has no libssl, so the first use of System.Security.Cryptography would end the process. "
                "An Android game's C# compiles for android-arm64 or android-arm, whose cryptography is Android's own (manual 22, \"Android\")";
        return false;
    }
    // the export's name as the dynamic string table holds it
    std::string exported(1, '\0');
    exported += kGameJavaLoad;
    exported += '\0';
    if (text.find(exported) == std::string_view::npos) {
        error = file + " exports no " + std::string(kGameJavaLoad) + ", which starts .NET's cryptography on Android: without it the first use of System.Security.Cryptography would end the process (manual 22, \"Android\")";
        return false;
    }
    return true;
}

bool check_native_library(std::span<const std::uint8_t> b, std::string_view name, std::string& error) {
    return check_native_library(b, name, "arm64-v8a", error);
}

bool check_native_library(std::span<const std::uint8_t> b, std::string_view name, std::string_view abi, std::string& error) {
    const auto fail = [&](const std::string& why) { error = "player.native_libraries: " + std::string(name) + " " + why; return false; };
    if (!valid_abi(abi)) return fail("names unknown Android ABI " + std::string(abi));
    const bool arm64 = abi == "arm64-v8a";
    const std::uint64_t required_align = arm64 ? kLibraryAlignment : kArm32LibraryAlignment;
    const auto u16 = [&](std::size_t at) { return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8); };
    const auto u32 = [&](std::size_t at) { return u16(at) | (u16(at + 2) << 16); };
    const auto u64 = [&](std::size_t at) { return static_cast<std::uint64_t>(u32(at)) | (static_cast<std::uint64_t>(u32(at + 4)) << 32); };
    if (name.size() <= 6 || !name.starts_with("lib") || !name.ends_with(".so")) return fail("is not named lib<name>.so, the only name the system installs from lib/" + std::string(abi));
    if (same_file_name(name, kPlayerLibrary) || same_file_name(name, kGameLibrary) || same_file_name(name, kValidationLayer) || std::ranges::any_of(kArCoreLibraries, [&](std::string_view a) { return same_file_name(name, a); }))
        return fail("is the name of a library the build packs itself");
    if (name.starts_with("libVkLayer")) return fail("is named as a Vulkan layer (libVkLayer*.so), which the system's Vulkan loader offers to every instance of the app");
    const std::size_t min_header = arm64 ? 64 : 52;
    if (b.size() < min_header || b[0] != 0x7F || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') return fail("is not an ELF library");
    if (b[4] != (arm64 ? 2 : 1) || b[5] != 1) return fail(std::string("is not a ") + (arm64 ? "64" : "32") + "-bit little-endian library, which " + std::string(abi) + " is");
    const std::uint32_t type = u16(16), machine = u16(18);
    if (type != 3) return fail("is not a shared object (ELF type " + std::to_string(type) + ")");
    const std::uint32_t want_machine = arm64 ? 183u : 40u;
    if (machine != want_machine) {
        const std::string isa = machine == 62 ? "x86-64 (x86_64)" : machine == 3 ? "x86" : machine == 40 ? "32-bit ARM (armeabi-v7a)" : machine == 183 ? "AArch64 (arm64-v8a)" : machine == 243 ? "RISC-V (riscv64)" : "machine " + std::to_string(machine);
        return fail("is built for " + isa + ", not " + std::string(arm64 ? "AArch64" : "32-bit ARM") + " (" + std::string(abi) + ")");
    }
    const std::uint64_t phoff = arm64 ? u64(32) : static_cast<std::uint64_t>(u32(28));
    const std::uint32_t phentsize = arm64 ? u16(54) : u16(42), phnum = arm64 ? u16(56) : u16(44);
    const std::uint32_t want_phent = arm64 ? 56u : 32u;
    if (phentsize != want_phent || phoff > b.size() || static_cast<std::uint64_t>(phnum) * want_phent > b.size() - phoff) return fail("has its program header table outside the file");
    struct Segment { std::uint32_t type; std::uint64_t offset, vaddr, filesz, memsz, align; };
    std::vector<Segment> segments;
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(want_phent) * i;
        if (arm64) segments.push_back({u32(at), u64(at + 8), u64(at + 16), u64(at + 32), u64(at + 40), u64(at + 48)});
        else segments.push_back({u32(at), u32(at + 4), u32(at + 8), u32(at + 16), u32(at + 20), u32(at + 28)});
    }
    // man7.org/linux/man-pages/man5/elf.5.html: a LOAD's file bytes inside the file and no larger than its memory, sorted by address,
    // p_align a power of two with offset and address congruent modulo it; PT_INTERP is meaningful only for executable files
    constexpr std::uint32_t kLoad = 1, kInterp = 3, kRelro = 0x6474E552u;
    const std::uint64_t max_addr = arm64 ? ~std::uint64_t{0} : std::uint64_t{0xFFFFFFFFu};
    std::uint64_t loads = 0, last_end = 0;
    for (const Segment& s : segments) {
        if (s.type == kInterp) return fail("has a PT_INTERP segment: it is an executable, not a library");
        if (s.type != kLoad) continue;
        if (s.offset > b.size() || s.filesz > b.size() - s.offset) return fail("has a LOAD segment whose bytes lie outside the file");
        if (s.filesz > s.memsz) return fail("has a LOAD segment larger in the file than in memory");
        if (s.vaddr > max_addr || s.memsz > max_addr - s.vaddr) return fail("has a LOAD segment that runs past the end of the address space");
        if (s.vaddr < last_end) return fail("has LOAD segments that overlap or are not sorted by address");
        if (s.align < required_align)
            return fail("has a LOAD segment aligned to " + std::to_string(s.align) + " bytes, under the " + std::to_string(required_align) +
                        (arm64 ? " a device with 16 KB pages maps: link it with -Wl,-z,max-page-size=16384" : " a 32-bit ARM device maps: link it with -Wl,-z,max-page-size=4096"));
        if ((s.align & (s.align - 1)) != 0) return fail("has a LOAD segment aligned to " + std::to_string(s.align) + " bytes, which is no power of two");
        if (s.offset % s.align != s.vaddr % s.align) return fail("has a LOAD segment whose offset and address differ modulo its alignment");
        last_end = s.vaddr + s.memsz;
        ++loads;
    }
    if (loads == 0) return fail("has no LOAD segment");
    // developer.android.com/guide/practices/page-sizes: a RELRO end shares no page with writable data
    for (const Segment& r : segments) {
        if (r.type != kRelro) continue;
        if (r.vaddr > max_addr || r.memsz > max_addr - r.vaddr) return fail("has a RELRO segment that runs past the end of the address space");
        if ((r.vaddr + r.memsz) % required_align == 0) continue;
        const auto owner = std::find_if(segments.begin(), segments.end(), [&](const Segment& s) { return s.type == kLoad && s.vaddr <= r.vaddr && r.vaddr - s.vaddr < s.memsz; });
        if (owner != segments.end() && owner->vaddr + owner->memsz != r.vaddr + r.memsz)
            return fail(std::string("ends its RELRO segment off a ") + (arm64 ? "16 KiB" : "4 KiB") + " page with writable data after it: link it with -Wl,-z,max-page-size=" + std::to_string(required_align));
    }
    return true;
}

ArCoreManifest arcore_manifest(const ApkSettings& s) {
    ArCoreManifest m;
    if (s.ar.empty()) return m;
    // developers.google.com/ar/develop/c/enable-arcore: the camera, the Play Store's filter of an AR Required app, its meta-data
    m.top = "    <uses-permission android:name=\"android.permission.CAMERA\"/>\n";
    if (s.ar == "required") m.top += "    <uses-feature android:name=\"android.hardware.camera.ar\"/>\n";
    // the AAR's own manifest, which Gradle's manifest merger would add
    m.top += "    <queries>\n        <package android:name=\"com.google.ar.core\"/>\n        <package android:name=\"com.android.vending\"/>\n"
             "        <intent>\n            <action android:name=\"com.google.android.play.core.install.BIND_INSTALL_SERVICE\"/>\n        </intent>\n    </queries>\n";
    m.application = "        <meta-data android:name=\"com.google.ar.core\" android:value=\"" + s.ar + "\"/>\n";
    m.application += "        <meta-data android:name=\"com.google.ar.core.min_apk_version\" android:value=\"" + xml(s.arcore_min_apk_version) + "\"/>\n";
    m.application += "        <activity android:name=\"com.google.ar.core.InstallActivity\" android:configChanges=\"keyboardHidden|orientation|screenSize\" android:excludeFromRecents=\"true\" "
                     "android:exported=\"false\" android:launchMode=\"singleTop\" android:theme=\"@android:style/Theme.Material.Light.Dialog.Alert\"/>\n";
    return m;
}

std::string manifest_xml(const ApkSettings& s) {
    std::string m = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    m += "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" package=\"" + s.package + "\" android:versionCode=\"" + std::to_string(s.version_code) + "\" android:versionName=\"" + xml(s.version_name) + "\">\n";
    m += "    <uses-sdk android:minSdkVersion=\"" + std::to_string(kMinSdk) + "\" android:targetSdkVersion=\"" + std::to_string(kTargetSdk) + "\"/>\n";
    if (s.kiosk) m += "    <uses-permission android:name=\"android.permission.RECEIVE_BOOT_COMPLETED\"/>\n";
    // developer.android.com/training/data-storage/shared/media: MediaStore takes the app's own items without a permission from API 29 on
    if (s.share) m += "    <uses-permission android:name=\"android.permission.WRITE_EXTERNAL_STORAGE\" android:maxSdkVersion=\"28\"/>\n";
    // developer.android.com/reference/android/Manifest.permission#VIBRATE: a normal permission, granted at install
    if (s.haptics) m += "    <uses-permission android:name=\"android.permission.VIBRATE\"/>\n";
    ArCoreManifest arcore = arcore_manifest(s);
    // developer.android.com/reference/android/speech/tts/TextToSpeech: an app targeting Android 11 declares the engines' service it binds
    if (s.speech) {
        const std::string_view intent = "        <intent>\n            <action android:name=\"android.intent.action.TTS_SERVICE\"/>\n        </intent>\n";
        if (const std::size_t end = arcore.top.find("    </queries>\n"); end != std::string::npos) arcore.top.insert(end, intent);
        else arcore.top += "    <queries>\n" + std::string(intent) + "    </queries>\n";
    }
    const std::vector<const ProjectJava*> owners = java_owners(s);
    m += arcore.top;
    for (const ProjectJava* j : owners) m += j->manifest_top;
    m += "    <application android:label=\"" + xml(s.label) + "\" android:icon=\"@mipmap/ic_launcher\" android:theme=\"@style/JageTheme\" android:hasCode=\"true\" android:extractNativeLibs=\"false\" android:enableOnBackInvokedCallback=\"true\"";
    m += s.framework_backup ? " android:allowBackup=\"true\" android:fullBackupContent=\"@xml/jage_backup\" android:dataExtractionRules=\"@xml/jage_extraction\"" :
                              " android:allowBackup=\"false\"";
    if (s.debuggable && s.test_only) m += " android:testOnly=\"true\"";
    m += s.debuggable ? " android:debuggable=\"true\">\n" : ">\n";
    m += "        <meta-data android:name=\"io.jage.engine\" android:value=\"" + xml(core::engine_mark()) + "\"/>\n";
    // the engine draws into the window's surface itself: without the framework's renderer the start loads no second graphics context
    const bool project_names_it = std::any_of(owners.begin(), owners.end(), [](const ProjectJava* j) {
        return std::any_of(j->activity_attributes.begin(), j->activity_attributes.end(), [](const auto& a) { return a.first == kHardwareAccelerated; });
    });
    const std::string accelerated = project_names_it ? std::string() : " " + std::string(kHardwareAccelerated) + "=\"false\"";
    m += "        <activity android:name=\"" + std::string(kActivity) + "\" android:exported=\"true\" android:launchMode=\"singleTask\"" + accelerated + " android:configChanges=\"" + std::string(kConfigChanges) + "\" android:screenOrientation=\"" + s.orientation + "\"";
    for (const ProjectJava* j : owners)
        for (const auto& [name, value] : j->activity_attributes) m += " " + name + "=\"" + xml(value) + "\"";
    m += ">\n";
    m += "            <meta-data android:name=\"android.app.lib_name\" android:value=\"jage_player\"/>\n";
    m += "            <intent-filter>\n                <action android:name=\"android.intent.action.MAIN\"/>\n                <category android:name=\"android.intent.category.LAUNCHER\"/>\n            </intent-filter>\n";
    if (s.kiosk) m += "            <intent-filter>\n                <action android:name=\"android.intent.action.MAIN\"/>\n                <category android:name=\"android.intent.category.HOME\"/>\n                <category android:name=\"android.intent.category.DEFAULT\"/>\n            </intent-filter>\n";
    for (const ProjectJava* j : owners) m += j->manifest_activity;
    m += "        </activity>\n";
    // NativeActivity reads the library's name from the component that was started; no LAUNCHER filter, which would show a second icon
    if (!s.former_activity.empty()) {
        m += "        <activity-alias android:name=\"" + s.former_activity + "\" android:targetActivity=\"" + std::string(kActivity) + "\" android:exported=\"true\">\n            <meta-data android:name=\"android.app.lib_name\" android:value=\"jage_player\"/>\n";
        if (s.kiosk) m += "            <intent-filter>\n                <action android:name=\"android.intent.action.MAIN\"/>\n                <category android:name=\"android.intent.category.HOME\"/>\n                <category android:name=\"android.intent.category.DEFAULT\"/>\n            </intent-filter>\n";
        m += "        </activity-alias>\n";
    }
    if (s.kiosk) {
        m += "        <receiver android:name=\"" + s.admin_receiver + "\" android:permission=\"android.permission.BIND_DEVICE_ADMIN\" android:exported=\"true\">\n";
        m += "            <meta-data android:name=\"android.app.device_admin\" android:resource=\"@xml/device_admin\"/>\n";
        m += "            <intent-filter>\n                <action android:name=\"android.app.action.DEVICE_ADMIN_ENABLED\"/>\n            </intent-filter>\n        </receiver>\n";
        m += "        <receiver android:name=\"" + std::string(kBootReceiver) + "\" android:exported=\"false\">\n";
        m += "            <intent-filter>\n                <action android:name=\"android.intent.action.BOOT_COMPLETED\"/>\n            </intent-filter>\n        </receiver>\n";
    }
    if (s.share)
        m += "        <provider android:name=\"" + std::string(kShareProvider) + "\" android:authorities=\"" + s.package + ".jageshare\" android:exported=\"false\" android:grantUriPermissions=\"true\"/>\n";
    m += arcore.application;
    for (const ProjectJava* j : owners) m += j->manifest_application;
    m += "    </application>\n</manifest>\n";
    return m;
}

std::vector<const ProjectJava*> java_owners(const ApkSettings& s) {
    std::vector<const ProjectJava*> out = {&s.java};
    for (const ProjectJava& j : s.package_java) out.push_back(&j);
    return out;
}

namespace {

std::string owner_name(const ProjectJava& j) { return j.name.empty() ? std::string("the project") : "the package " + j.name; }

// the elements at `depth` of an XML text with the value of `attribute`, empty when absent; comments and declarations skipped
std::vector<std::pair<std::string, std::string>> xml_elements(std::string_view text, std::size_t depth, std::string_view attribute) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t level = 0;
    for (std::size_t at = text.find('<'); at != std::string_view::npos; at = text.find('<', at)) {
        if (text.substr(at, 4) == "<!--") { at = text.find("-->", at); if (at == std::string_view::npos) break; continue; }
        if (text.substr(at, 2) == "<?" || text.substr(at, 2) == "<!") { at = text.find('>', at); if (at == std::string_view::npos) break; continue; }
        std::size_t end = at + 1;
        for (char quote = '\0'; end < text.size() && (quote != '\0' || text[end] != '>'); ++end)
            if (text[end] == '"' || text[end] == '\'') quote = quote == '\0' ? text[end] : quote == text[end] ? '\0' : quote;
        if (end >= text.size()) break;
        const std::string_view tag = text.substr(at + 1, end - at - 1);
        at = end;
        if (tag.starts_with("/")) { if (level > 0) --level; continue; }
        const bool closed = tag.ends_with("/");
        if (level == depth) {
            const std::size_t name_end = std::min(tag.find_first_of(" \t\r\n/"), tag.size());
            std::string value;
            for (std::size_t a = tag.find(attribute); a != std::string_view::npos; a = tag.find(attribute, a + 1)) {
                if (a == 0 || (tag[a - 1] != ' ' && tag[a - 1] != '\t' && tag[a - 1] != '\r' && tag[a - 1] != '\n')) continue;
                std::size_t v = a + attribute.size();
                while (v < tag.size() && (tag[v] == ' ' || tag[v] == '\t' || tag[v] == '\r' || tag[v] == '\n')) ++v;
                if (v >= tag.size() || tag[v] != '=') continue;
                ++v;
                while (v < tag.size() && (tag[v] == ' ' || tag[v] == '\t' || tag[v] == '\r' || tag[v] == '\n')) ++v;
                if (v >= tag.size() || (tag[v] != '"' && tag[v] != '\'')) continue;
                const std::size_t close = tag.find(tag[v], v + 1);
                if (close != std::string_view::npos) value = std::string(tag.substr(v + 1, close - v - 1));
                break;
            }
            out.emplace_back(std::string(tag.substr(0, name_end)), std::move(value));
        }
        if (!closed) ++level;
    }
    return out;
}

}  // namespace

bool check_java_owners(const ApkSettings& s, std::string_view project, std::string& error) {
    // what each name is defined by: the owner and the file
    std::map<std::string, std::pair<const ProjectJava*, std::string>> defined;
    const auto define = [&](std::string_view what, const std::string& key, const ProjectJava& j, const std::string& where) {
        const auto [it, fresh] = defined.emplace(std::string(what) + " " + key, std::make_pair(&j, where));
        if (fresh) return true;
        error = std::string(what) + " " + key + " is defined twice: by " + owner_name(*it->second.first) + " (" + it->second.second + ") and by " + owner_name(j) + " (" + where + ")";
        return false;
    };
    for (const ProjectJava* j : java_owners(s)) {
        const std::string root = j->root.empty() ? std::string(project) : j->root;
        for (std::size_t i = 0; i < j->sources.size() && i < j->classes.size(); ++i)
            if (!define("the class", j->classes[i], *j, j->sources[i])) return false;
        for (const std::string& rel : j->libraries) {
            ApkTree jar;
            std::string why;
            if (!jar.open(platform::join(root, rel), "", why)) { error = owner_name(*j) + "'s class jar " + rel + " cannot be read: " + why; return false; }
            for (const std::string& entry : jar.names()) {
                if (!entry.ends_with(".class") || entry.starts_with("META-INF/") || platform::file_name(entry) == "module-info.class") continue;
                std::string name = entry.substr(0, entry.size() - 6);
                replace_all(name, "/", ".");
                if (!define("the class", name, *j, rel + "!" + entry)) return false;
            }
        }
        for (const std::string& f : j->resource_files) {
            const std::string folder = f.substr(0, f.find('/'));
            const std::string where = j->resources + "/" + f;
            if (!folder.starts_with("values")) {
                const std::string_view name = platform::file_name(f);
                if (!define("the resource", folder + "/" + std::string(name.substr(0, name.find('.'))), *j, where)) return false;
                continue;
            }
            std::string text;
            if (!platform::read_text(platform::join(platform::join(root, j->resources), f), text)) { error = "cannot read " + platform::join(platform::join(root, j->resources), f); return false; }
            for (const auto& [tag, name] : xml_elements(text, 1, "name"))
                if (!name.empty() && !define("the resource", folder + "/" + tag + "/" + name, *j, where)) return false;
        }
        using Fragment = std::tuple<std::string_view, const std::string*, const std::string*>;
        const std::array<Fragment, 3> fragments = {Fragment{"manifest_top", &j->manifest_top, &j->manifest_top_path}, Fragment{"manifest_application", &j->manifest_application, &j->manifest_application_path},
                                                   Fragment{"manifest_activity", &j->manifest_activity, &j->manifest_activity_path}};
        for (const auto& [key, text, path] : fragments)
            for (const auto& [tag, name] : xml_elements(*text, 0, "android:name"))
                if (!name.empty() && !define("the manifest element", "<" + tag + " android:name=\"" + name + "\"> of " + std::string(key), *j, *path)) return false;
        for (const auto& [name, value] : j->activity_attributes)
            if (!define("the activity attribute", name, *j, "activity_attributes")) return false;
    }
    return true;
}

std::string backup_xml(const ApkSettings& s, bool extraction) {
    const std::string include = "<include domain=\"file\" path=\"" + xml(s.data_folder) + "/jage-storage/local\"/>";
    if (!extraction) return "<full-backup-content>" + include + "</full-backup-content>\n";
    return "<data-extraction-rules><cloud-backup>" + include + "</cloud-backup><device-transfer>" + include +
           "</device-transfer></data-extraction-rules>\n";
}

std::string device_admin_xml(const ApkSettings& s) { return s.kiosk ? detail::kAndroidAdminXml : ""; }

std::string device_owner_command(const ApkSettings& s, std::string_view serial) {
    return s.kiosk ? "adb -s " + (serial.empty() ? std::string("<serial>") : std::string(serial)) + " shell dpm set-device-owner " + s.package + "/" + s.admin_receiver : std::string();
}

bool shell_blocks(std::string_view text, bool kiosk, bool ar, bool screen, bool permission, bool fullscreen, bool edges, std::string& out, std::string& error) {
    out.clear();
    std::vector<bool> open;
    std::size_t line_number = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        ++line_number;
        std::string_view marker = line.substr(std::min(line.find_first_not_of(' '), line.size()));
        if (!marker.starts_with("// @jage ")) {
            if (std::find(open.begin(), open.end(), false) == open.end()) out.append(line).push_back('\n');
            continue;
        }
        marker.remove_prefix(9);
        if (marker == "end") {
            if (open.empty()) { error = "line " + std::to_string(line_number) + ": // @jage end without a block"; return false; }
            open.pop_back();
            continue;
        }
        bool keep = !marker.empty();
        for (std::size_t from = 0; from < marker.size();) {
            const std::size_t space = std::min(marker.find(' ', from), marker.size());
            const std::string_view feature = marker.substr(from, space - from);
            if (feature == "kiosk") keep = keep && kiosk;
            else if (feature == "ar") keep = keep && ar;
            else if (feature == "screen") keep = keep && screen;
            else if (feature == "permission") keep = keep && permission;
            else if (feature == "fullscreen") keep = keep && fullscreen;
            else if (feature == "edges") keep = keep && edges;
            else { error = "line " + std::to_string(line_number) + ": // @jage names " + std::string(feature) + ", not kiosk, ar, screen, permission, fullscreen or edges"; return false; }
            from = space + 1;
        }
        open.push_back(keep);
    }
    if (!open.empty()) { error = std::to_string(open.size()) + " // @jage block without its end"; return false; }
    return true;
}

std::vector<JavaSource> shell_sources(const ApkSettings& s) {
    std::string activity, error;
    // the activity's permission dialog: the AR camera and the gallery's storage permission up to API 28
    if (!shell_blocks(detail::kAndroidShellSource, s.kiosk, !s.ar.empty(), s.keep_screen_on, !s.ar.empty() || s.share, s.fullscreen, s.edge_touches, activity, error)) return {};
    std::vector<JavaSource> out = {{"JageActivity.java", activity}, {"JageCallback.java", detail::kAndroidCallbackSource}};
    if (s.kiosk) {
        const std::size_t dot = s.admin_receiver.rfind('.');
        const std::string cls = s.admin_receiver.substr(dot + 1);
        std::string admin = detail::kAndroidAdminSource;
        replace_all(admin, "io.jage.shell", s.admin_receiver.substr(0, dot));
        replace_all(admin, "JageDeviceAdminReceiver", cls);
        if (s.admin_receiver != kDeviceAdmin) replace_all(out[0].text, "JageDeviceAdminReceiver.class", s.admin_receiver + ".class");
        out.push_back({cls + ".java", std::move(admin)});
        out.push_back({"JageBootReceiver.java", detail::kAndroidBootSource});
    }
    if (s.speech) out.push_back({"JageSpeech.java", detail::kAndroidSpeechSource});
    if (s.share) {
        out.push_back({"JageShare.java", detail::kAndroidShareSource});
        out.push_back({"JageShareProvider.java", detail::kAndroidShareProviderSource});
    }
    if (s.haptics) out.push_back({"JageHaptics.java", detail::kAndroidHapticsSource});
    return out;
}

std::string adaptive_icon_xml(const AppSettings& app) {
    if (app.android_icon_foreground.empty() || app.android_icon_background.empty()) return {};
    // the layers are mipmap images of the densities, the background a colour resource when it names a colour
    std::string m = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<adaptive-icon xmlns:android=\"http://schemas.android.com/apk/res/android\">\n";
    m += std::string("    <background android:drawable=\"@") + (app.android_icon_background[0] == '#' ? "color" : "mipmap") + "/ic_launcher_background\"/>\n";
    m += "    <foreground android:drawable=\"@mipmap/ic_launcher_foreground\"/>\n";
    if (!app.android_icon_monochrome.empty()) m += "    <monochrome android:drawable=\"@mipmap/ic_launcher_monochrome\"/>\n";
    return m + "</adaptive-icon>\n";
}

std::string adaptive_icon_colour_xml(const AppSettings& app) {
    if (app.android_icon_foreground.empty() || app.android_icon_background.empty() || app.android_icon_background[0] != '#') return {};
    std::string hex = app.android_icon_background.substr(1);
    for (char& c : hex) c = static_cast<char>(c >= 'a' && c <= 'f' ? c - 'a' + 'A' : c);
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<resources>\n    <color name=\"ic_launcher_background\">#FF" + hex + "</color>\n</resources>\n";
}

std::string theme_xml(const ApkSettings& s) {
    char colour[16];
    std::snprintf(colour, sizeof(colour), "#FF%02X%02X%02X", s.background[0], s.background[1], s.background[2]);
    return std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<resources>\n    <color name=\"jage_background\">") + colour + "</color>\n" +
           "    <style name=\"JageTheme\" parent=\"@android:style/Theme.DeviceDefault.NoActionBar" + (s.fullscreen ? ".Fullscreen" : "") + "\">\n        <item name=\"android:windowBackground\">@color/jage_background</item>\n    </style>\n</resources>\n";
}

std::string theme_v31_xml(const ApkSettings& s) {
    // Android 12 and newer draw their own starting window: the splash's colour and no icon, so the engine's splash follows as one picture
    return std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<resources>\n    <style name=\"JageTheme\" parent=\"@android:style/Theme.DeviceDefault.NoActionBar") + (s.fullscreen ? ".Fullscreen" : "") +
           "\">\n        <item name=\"android:windowBackground\">@color/jage_background</item>\n        <item name=\"android:windowSplashScreenBackground\">@color/jage_background</item>\n"
           "        <item name=\"android:windowSplashScreenAnimatedIcon\">@android:color/transparent</item>\n    </style>\n</resources>\n";
}

std::string asset_index(std::vector<std::string> paths) {
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    std::string out;
    for (const std::string& p : paths) out += p + "\n";
    return out;
}

bool apk_entry_before(std::string_view a, std::string_view b) noexcept {
    const int ra = rank(a), rb = rank(b);
    if (ra != rb) return ra < rb;
    return ra == 1 ? dex_number(a) < dex_number(b) : a < b;
}

bool stored_entry(std::string_view name) noexcept {
    if (name == "resources.arsc" || (name.starts_with("lib/") && name.ends_with(".so")) || name.ends_with(".jagepack")) return true;
    constexpr std::array<std::string_view, 32> kNoCompress = {".jpg", ".jpeg", ".png", ".gif", ".webp", ".wav", ".mp2", ".mp3", ".ogg", ".aac", ".mid", ".midi", ".smf", ".jet", ".rtttl", ".imy",
                                                              ".xmf", ".amr", ".awb", ".mpg", ".mpeg", ".mp4", ".m4a", ".m4v", ".3gp", ".3gpp", ".3g2", ".3gpp2", ".wma", ".wmv", ".webm", ".mkv"};
    constexpr auto lower = [](char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
    return std::any_of(kNoCompress.begin(), kNoCompress.end(), [&](std::string_view ext) {
        return name.size() >= ext.size() && std::equal(ext.begin(), ext.end(), name.end() - static_cast<std::ptrdiff_t>(ext.size()), [&](char e, char c) { return e == lower(c); });
    });
}

namespace {

// The module's part `id` when it passes the quick check in `tool_home`; empty otherwise, and `broken` names an installed part that fails it.
std::string module_root(std::string_view tool_home, std::string_view id, std::string& broken) {
    const ToolPart* part = tool_part(id);
    std::string error;
    if (tool_home.empty() || part == nullptr) return {};
    if (quick_check_part(tool_home, *part, error)) return tool_part_root(tool_home, *part, tool_host());
    ToolPartRecord r;
    std::string ignored;
    if (broken.empty() && read_tool_part(tool_part_folder(tool_home, *part), r, ignored) != ToolPartState::Missing)
        broken = "; JAGE's own " + std::string(id) + " part does not verify (" + error + "): jage engine module verify android names its repair";
    return {};
}

// How the user gets JAGE's own copy: a part of it that does not verify, else its install.
std::string module_way(const std::string& broken) { return broken.empty() ? std::string(", or install JAGE's own copy with jage engine module install android") : broken; }

}  // namespace

bool find_tools(std::string_view sdk_option, std::string_view jdk_option, std::string_view tool_home, Tools& t, std::string& missing) {
    t = Tools{};
    missing.clear();
    const std::string sdkmanager = "sdkmanager \"build-tools;" + std::string(kBuildTools) + "\" \"platforms;" + std::string(kPlatform) + "\"";
    std::string broken;
    std::string sdk(sdk_option);
    t.sdk_source = std::string(kFromOption);
    if (sdk.empty() && !module_root(tool_home, "build-tools", broken).empty() && !module_root(tool_home, "platform", broken).empty()) {
        sdk = platform::join(std::string(tool_home), "android-sdk");
        t.sdk_source = std::string(kFromModule);
    }
    if (sdk.empty()) {
        t.sdk_source = std::string(kFromEnvironment);
        if (!platform::get_env("ANDROID_HOME", sdk)) sdk.clear();
        else if (platform::is_absolute(sdk)) platform::admit_engine_reads(sdk);  // the starter's
    }
    if (sdk.empty()) { missing = "the Android SDK: set ANDROID_HOME to it or pass --sdk <dir>, with " + sdkmanager + " installed" + module_way(broken); return false; }
    t.sdk = platform::normalize(sdk);
    if (!platform::is_directory(t.sdk)) { missing = "the Android SDK at " + t.sdk + " (ANDROID_HOME or --sdk) is no folder" + module_way(broken); return false; }
    t.build_tools = platform::join(t.sdk, "build-tools/" + std::string(kBuildTools));
    t.aapt2 = platform::join(t.build_tools, exe("aapt2"));
    t.zipalign = platform::join(t.build_tools, exe("zipalign"));
    t.d8_jar = platform::join(t.build_tools, "lib/d8.jar");
    t.apksigner_jar = platform::join(t.build_tools, "lib/apksigner.jar");
    for (const std::string* f : {&t.aapt2, &t.zipalign, &t.d8_jar, &t.apksigner_jar})
        if (!platform::exists(*f)) { missing = "the Android SDK build-tools " + std::string(kBuildTools) + " (no " + *f + "): install them with sdkmanager \"build-tools;" + std::string(kBuildTools) + "\"" + module_way(broken); return false; }
    t.android_jar = platform::join(t.sdk, "platforms/" + std::string(kPlatform) + "/android.jar");
    if (!platform::exists(t.android_jar)) { missing = "the Android SDK platform " + std::string(kPlatform) + " (no " + t.android_jar + "): install it with sdkmanager \"platforms;" + std::string(kPlatform) + "\"" + module_way(broken); return false; }
    std::string jdk(jdk_option);
    t.jdk_source = std::string(kFromOption);
    if (jdk.empty()) {
        jdk = module_root(tool_home, "jdk", broken);
        t.jdk_source = std::string(kFromModule);
    }
    if (jdk.empty()) {
        t.jdk_source = std::string(kFromEnvironment);
        if (!platform::get_env("JAVA_HOME", jdk)) jdk.clear();
        else if (platform::is_absolute(jdk)) platform::admit_engine_reads(jdk);
    }
    if (jdk.empty()) { missing = "a JDK 17 or newer for javac, d8, keytool and apksigner: set JAVA_HOME to it or pass --jdk <dir>" + module_way(broken); return false; }
    t.jdk = platform::normalize(jdk);
    t.java = platform::join(t.jdk, "bin/" + exe("java"));
    t.javac = platform::join(t.jdk, "bin/" + exe("javac"));
    t.keytool = platform::join(t.jdk, "bin/" + exe("keytool"));
    t.jarsigner = platform::join(t.jdk, "bin/" + exe("jarsigner"));
    for (const std::string* f : {&t.java, &t.javac, &t.keytool})
        if (!platform::exists(*f)) { missing = "a JDK at " + t.jdk + " (JAVA_HOME or --jdk): it has no " + *f + module_way(broken); return false; }
    return true;
}

bool find_ndk(std::string_view sdk_option, std::string_view version, std::string_view tool_home, Ndk& n, std::string& error) {
    n = Ndk{};
    std::string root, broken;
    if (!sdk_option.empty() && platform::is_directory(platform::join(std::string(sdk_option), "ndk/" + std::string(version)))) {
        root = platform::join(std::string(sdk_option), "ndk/" + std::string(version));
        n.source = std::string(kFromOption);
    }
    const ToolPart* part = tool_part("ndk");
    if (root.empty() && part != nullptr && part->version == version) {
        root = module_root(tool_home, "ndk", broken);
        n.source = std::string(kFromModule);
    }
    const std::string how = "install NDK " + std::string(version) + " with sdkmanager \"ndk;" + std::string(version) + "\" or set ANDROID_NDK_ROOT to it" + (version == kNdk ? module_way(broken) : std::string());
    if (root.empty()) {
        n.source = std::string(kFromEnvironment);
        if (!platform::get_env("ANDROID_NDK_ROOT", root) || root.empty()) {
            if (!platform::get_env("ANDROID_NDK_HOME", root) || root.empty()) {
                std::string sdk;
                if (platform::get_env("ANDROID_HOME", sdk) && !sdk.empty()) root = platform::join(sdk, "ndk/" + std::string(version));
                else root.clear();
            }
        }
        if (platform::is_absolute(root)) platform::admit_engine_reads(root);  // the starter's
    }
    if (root.empty()) { error = "an Android client's C# links with the Android NDK: " + how; return false; }
    n.root = platform::normalize(root);
    std::string props;
    if (!platform::read_text(platform::join(n.root, "source.properties"), props)) { error = "no Android NDK at " + n.root + " (no source.properties): " + how; return false; }
    for (std::size_t at = 0; at < props.size();) {
        const std::size_t end = std::min(props.find('\n', at), props.size());
        std::string_view line(props.data() + at, end - at);
        if (line.starts_with("Pkg.BaseRevision")) {
            line.remove_prefix(line.find('=') == std::string_view::npos ? line.size() : line.find('=') + 1);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
            while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.remove_suffix(1);
            n.version = std::string(line);
        }
        at = end + 1;
    }
    if (n.version != version) { error = "the Android NDK at " + n.root + " is '" + n.version + "', the engine's Android runtime was built with " + std::string(version) + ": " + how; return false; }
    const std::string host = host_platform();
    const std::string prebuilt = host == "macos" ? "darwin-x86_64" : host == "windows" ? "windows-x86_64" : "linux-x86_64";
    const std::string bin = platform::join(n.root, "toolchains/llvm/prebuilt/" + prebuilt + "/bin");
    n.clang = platform::join(bin, exe("clang"));
    n.objcopy = platform::join(bin, exe("llvm-objcopy"));
    for (const std::string* f : {&n.clang, &n.objcopy})
        if (!platform::exists(*f)) { error = "the Android NDK at " + n.root + " has no " + *f + (version == kNdk ? module_way(broken) : std::string()); return false; }
    return true;
}

std::vector<std::pair<std::string, std::string>> child_environment(const Signing& s) {
    std::vector<std::pair<std::string, std::string>> env{{"JAGE_BUILD_SIGNING_KEY", ""}};
    if (!s.password_env.empty()) env.emplace_back(s.password_env, "");
    return env;
}

// The options' own rule here; every rule of the key and its password is the signing component's.
bool check_signing(const Signing& s, std::string& error) {
    if (!s.release()) {
        if (!s.alias.empty() || !s.password_env.empty() || !s.password_file.empty()) { error = "--key-alias, --keystore-pass-env and --keystore-pass-file go with --keystore"; return false; }
        return true;
    }
    codesign::Request r;
    r.kind = codesign::Kind::AndroidPackage;
    r.identity = "keystore:" + s.keystore;
    r.android.key_alias = s.alias;
    r.android.store_password = {s.password_env, s.password_file};
    if (codesign::check_identity(r, error)) return true;
    // the options go on the first line, so a command line after it stays one to copy
    if (error.find("password") != std::string::npos) error.insert(std::min(error.find('\n'), error.size()), " (--keystore-pass-env <variable> or --keystore-pass-file <file>)");
    return false;
}

bool check_keystore_trust(const Signing& s, bool release_key, std::string& error) {
    if (!s.release() || release_key) return true;
    error = "--keystore signs a product APK, and this build signs its content with the development seed, which everybody has, so its APK would take any app's arguments: "
            "add --release, which gives the game a key of its own; a test APK leaves out --keystore (the debug key, JAGE_ANDROID_DEBUG_KEYSTORE)";
    return false;
}

bool prepare_package(const ApkJob& job, PackageInputs& prepared, std::string& error) {
    prepared = PackageInputs{};
    const Tools& t = job.tools;
    const std::string tree = platform::join(job.out, std::string(kTreeFolder)), work = platform::join(job.out, std::string(kWorkFolder));
    const std::string res = platform::join(work, "res"), linked = platform::join(work, "linked");
    (void)platform::remove_directory(res);
    (void)platform::remove_directory(linked);
    // the manifest, the theme with the splash's colour and the launcher icon at every density
    if (!write_text(platform::join(work, "AndroidManifest.xml"), manifest_xml(job.settings), error) || !write_text(platform::join(res, "values/themes.xml"), theme_xml(job.settings), error) ||
        !write_text(platform::join(res, "values-v31/themes.xml"), theme_v31_xml(job.settings), error)) return false;
    if (job.settings.framework_backup &&
        (!write_text(platform::join(res, "xml/jage_backup.xml"), backup_xml(job.settings, false), error) ||
         !write_text(platform::join(res, "xml/jage_extraction.xml"), backup_xml(job.settings, true), error))) return false;
    if (job.settings.kiosk && !write_text(platform::join(res, "xml/device_admin.xml"), device_admin_xml(job.settings), error)) return false;
    std::vector<std::uint32_t> sizes;
    for (const Density& d : kDensities) sizes.push_back(d.size);
    std::vector<assets::IconPng> pngs;
    if (!app_icon_pngs(job.project, job.app, sizes, pngs, error)) return false;
    for (std::size_t i = 0; i < pngs.size(); ++i) {
        const std::string path = platform::join(res, std::string(kDensities[i].folder) + "/ic_launcher.png");
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, pngs[i].png)) { error = "cannot write " + path; return false; }
    }
    // the adaptive icon beside it: its layers at the 108 dp of each density and the XML that names them, which the system takes from API 26 over the legacy PNGs
    if (const std::string icon = adaptive_icon_xml(job.app); !icon.empty()) {
        if (!write_text(platform::join(res, std::string(kAdaptiveIconFolder) + "/ic_launcher.xml"), icon, error)) return false;
        if (const std::string colour = adaptive_icon_colour_xml(job.app); !colour.empty() && !write_text(platform::join(res, "values/ic_launcher_background.xml"), colour, error)) return false;
        std::vector<std::uint32_t> layer_sizes;
        for (const Density& d : kLayerDensities) layer_sizes.push_back(d.size);
        const auto layer = [&](std::string_view setting, const std::string& file, std::string_view name) {
            std::vector<assets::IconPng> images;
            if (!app_icon_source_pngs(job.project, "player.android_icon_" + std::string(setting), "layer", file, kLayerDensities[std::size(kLayerDensities) - 1].size, layer_sizes, images, error)) return false;
            for (std::size_t i = 0; i < images.size(); ++i) {
                const std::string path = platform::join(res, std::string(kLayerDensities[i].folder) + "/" + std::string(name) + ".png");
                if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, images[i].png)) { error = "cannot write " + path; return false; }
            }
            return true;
        };
        if (!layer("foreground", job.app.android_icon_foreground, "ic_launcher_foreground")) return false;
        if (job.app.android_icon_background[0] != '#' && !layer("background", job.app.android_icon_background, "ic_launcher_background")) return false;
        if (!job.app.android_icon_monochrome.empty() && !layer("monochrome", job.app.android_icon_monochrome, "ic_launcher_monochrome")) return false;
    }
    const std::string flats = platform::join(work, "res.zip");
    if (!platform::create_directories(linked)) { error = "cannot create " + linked; return false; }
    if (!compile_resources(t, res, flats, false, error)) return false;
    std::vector<std::string> link = {"link", "--output-to-dir", "-o", linked, "-I", t.android_jar, "--manifest", platform::join(work, "AndroidManifest.xml"), flats};
    const std::string gen = platform::join(work, "gen"), arcore_r = platform::join(gen, "com/google/ar/core/R.java");
    const std::vector<const ProjectJava*> owners = java_owners(job.settings);
    const auto root_of = [&job](const ProjectJava& j) { return j.root.empty() ? job.project : j.root; };
    const auto r_class = [&gen](std::string folder) { replace_all(folder, ".", "/"); return platform::join(gen, folder + "/R.java"); };
    const std::string app_r = r_class(job.settings.package);
    bool resources = false;
    std::vector<std::string> extra_r;  // a package's Java packages, each with the app's R class as a library's own
    for (const ProjectJava* j : owners) resources = resources || !j->resources.empty();
    for (const ProjectJava& j : job.settings.package_java)
        for (const std::string& c : j.classes)
            if (const std::size_t dot = c.rfind('.'); dot != std::string::npos && c.substr(0, dot) != job.settings.package && (job.arcore.empty() || c.substr(0, dot) != "com.google.ar.core"))
                extra_r.push_back(c.substr(0, dot));
    std::sort(extra_r.begin(), extra_r.end());
    extra_r.erase(std::unique(extra_r.begin(), extra_r.end()), extra_r.end());
    if (!resources) extra_r.clear();
    (void)platform::remove_directory(gen);
    for (const ProjectJava* j : owners) {
        if (j->resources.empty()) continue;
        // each owner's resources beside the engine's, and the app's R class for the sources
        const std::string own_flats = platform::join(work, j->name.empty() ? std::string("project-res.zip") : "package-" + j->name + "-res.zip");
        if (!compile_resources(t, platform::join(root_of(*j), j->resources), own_flats, false, error)) return false;
        link.push_back(own_flats);
    }
    for (const std::string& p : extra_r) link.insert(link.end(), {"--extra-packages", p});
    if (!job.arcore.empty()) {
        // the AAR's resources (its install activity's layout and strings) and their R class, which Gradle would generate for the library
        const std::string arcore_flats = platform::join(work, "arcore-res.zip");
        if (!compile_resources(t, platform::join(job.arcore, "res"), arcore_flats, true, error)) return false;
        link.insert(link.end(), {arcore_flats, "--extra-packages", "com.google.ar.core"});
    }
    // the resource arguments after the manifest, which the bundle's proto link takes as well
    prepared.link_inputs.assign(link.begin() + 8, link.end());
    if (!job.arcore.empty() || resources) {
        if (!platform::create_directories(gen)) { error = "cannot create " + gen; return false; }
        link.insert(link.end(), {"--java", gen});
    }
    // the bundle's resources get the APK's ids, which an AR app's R class in the shared dex holds
    if (!job.bundle.bundletool.empty()) link.insert(link.end(), {"--emit-ids", platform::join(work, "ids.txt")});
    if (!run("aapt2 link", t, t.aapt2, link, error)) {
        std::string parts;
        for (const ProjectJava* j : owners) {
            std::string own;
            for (const std::string* path : {&j->manifest_top_path, &j->manifest_application_path, &j->manifest_activity_path, &j->resources})
                if (!path->empty()) own += (own.empty() ? "" : ", ") + *path;
            if (!own.empty()) parts += (j->name.empty() ? "the project's parts of player.android_java in it: " : (parts.empty() ? "" : "; ") + std::string("the package ") + j->name + "'s parts of android_java in it: ") + own;
        }
        if (!parts.empty()) error += "\n(" + parts + "; " + platform::join(work, "AndroidManifest.xml") + " is the whole manifest)";
        return false;
    }
    // the Java shell (with an AR app's R class and the AAR's classes): compiled again only when an input or the tools changed
    const std::string java_dir = platform::join(work, "java"), classes = platform::join(work, "classes"), dex_dir = platform::join(work, "dex");
    const std::string dex = platform::join(dex_dir, "classes.dex"), stamp = platform::join(dex_dir, "stamp.txt");
    const std::vector<JavaSource> sources = shell_sources(job.settings);
    if (sources.empty()) { error = "the Java shell's // @jage blocks do not pair (engine/build/android/JageActivity.java)"; return false; }
    std::string source_text;
    for (const JavaSource& source : sources) source_text += source.text;
    std::string inputs = source_text + "\n" + t.build_tools + "\n" + t.jdk + "\n" + t.android_jar;
    std::string arcore_classes;
    if (!job.arcore.empty()) {
        std::string r_java;
        std::vector<std::uint8_t> jar;
        arcore_classes = platform::join(job.arcore, "classes.jar");
        if (!platform::read_text(arcore_r, r_java)) { error = "aapt2 link wrote no " + arcore_r; return false; }
        if (!read_bytes(arcore_classes, jar, error)) return false;
        inputs += "\n" + r_java + "\n" + core::sha256(jar).hex();
    }
    // a C# app: the classes .NET's cryptography calls, from the runtime pack its library was compiled with
    if (!job.dotnet_classes.empty()) {
        std::vector<std::uint8_t> jar;
        if (!read_bytes(job.dotnet_classes, jar, error)) return false;
        inputs += "\ndotnet " + core::sha256(jar).hex();
    }
    // each owner's files by their path in it and their hash; nothing is added without android_java
    if (std::any_of(owners.begin(), owners.end(), [](const ProjectJava* j) { return !j->empty(); })) {
        inputs += "\nandroid_java";
        const auto add = [&](const std::string& rel, const std::string& file) {
            std::vector<std::uint8_t> bytes;
            if (!read_bytes(file, bytes, error)) return false;
            inputs += "\n" + rel + " " + core::sha256(bytes).hex();
            return true;
        };
        for (const ProjectJava* j : owners) {
            if (!j->name.empty()) inputs += "\npackage " + j->name;
            const std::string root = root_of(*j);
            for (const std::string& rel : j->sources) if (!add(rel, platform::join(root, rel))) return false;
            for (const std::string& rel : j->libraries) if (!add(rel, platform::join(root, rel))) return false;
            for (const std::string& rel : j->resource_files) if (!add(j->resources + "/" + rel, platform::join(platform::join(root, j->resources), rel))) return false;
            for (const std::string* fragment : {&j->manifest_top, &j->manifest_application, &j->manifest_activity}) inputs += "\n" + core::sha256(*fragment).hex();
        }
        if (resources && !add(job.settings.package + ".R", app_r)) { error = "aapt2 link wrote no " + app_r; return false; }
        for (const std::string& p : extra_r) if (!add(p + ".R", r_class(p))) { error = "aapt2 link wrote no " + r_class(p); return false; }
    }
    const std::string want_stamp = core::sha256(inputs).hex() + "\n";
    std::string have_stamp;
    if (!platform::exists(dex) || !platform::read_text(stamp, have_stamp) || have_stamp != want_stamp) {
        (void)platform::remove_directory(classes);
        (void)platform::remove_directory(dex_dir);
        (void)platform::remove_directory(java_dir);
        if (!platform::create_directories(classes) || !platform::create_directories(dex_dir)) { error = "cannot create " + classes + " or " + dex_dir; return false; }
        std::string classpath = t.android_jar;
        for (const ProjectJava* j : owners)
            for (const std::string& rel : j->libraries) classpath += (host_platform() == "windows" ? ";" : ":") + platform::join(root_of(*j), rel);
        std::vector<std::string> javac = {"--release", "11", "-encoding", "UTF-8", "-implicit:none", "-classpath", classpath, "-d", classes};
        for (const JavaSource& source : sources) {
            std::string package = java_package(source.text);
            std::ranges::replace(package, '.', '/');
            const std::string path = platform::join(java_dir, package + "/" + source.file);
            if (!write_text(path, source.text, error)) return false;
            javac.push_back(path);
        }
        for (const ProjectJava* j : owners)
            for (const std::string& rel : j->sources) javac.push_back(platform::join(root_of(*j), rel));
        if (!arcore_classes.empty()) javac.push_back(arcore_r);
        if (resources) javac.push_back(app_r);
        for (const std::string& p : extra_r) javac.push_back(r_class(p));
        if (!run("javac", t, t.javac, javac, error)) return false;
        std::vector<std::string> d8 = {"-cp", t.d8_jar, "com.android.tools.r8.D8", "--release", "--min-api", std::to_string(kMinSdk), "--lib", t.android_jar, "--output", dex_dir};
        std::vector<std::string> class_files;
        if (!files_below(classes, "", class_files, error)) return false;
        std::sort(class_files.begin(), class_files.end());
        for (const std::string& file : class_files) if (file.ends_with(".class")) d8.push_back(platform::join(classes, file));
        if (!arcore_classes.empty()) d8.push_back(arcore_classes);
        if (!job.dotnet_classes.empty()) d8.push_back(job.dotnet_classes);
        for (const ProjectJava* j : owners)
            for (const std::string& rel : j->libraries) d8.push_back(platform::join(root_of(*j), rel));
        if (!run("d8", t, t.java, d8, error)) return false;
        if (!write_text(stamp, want_stamp, error)) return false;
    }
    // the entries in their fixed order with fixed dates: the zip holds no time and no path of this machine
    std::vector<ZipEntry>& entries = prepared.entries;
    std::vector<std::string> names;
    if (!files_below(linked, "", names, error)) return false;
    for (const std::string& n : names) {
        ZipEntry e{n, {}, !stored_entry(n)};
        if (!read_bytes(platform::join(linked, n), e.data, error)) return false;
        entries.push_back(std::move(e));
    }
    // classes.dex and every further dex file d8 wrote
    names.clear();
    if (!files_below(dex_dir, "", names, error)) return false;
    for (const std::string& n : names) {
        if (dex_number(n) == 0) continue;
        ZipEntry e{n, {}, true};
        if (!read_bytes(platform::join(dex_dir, n), e.data, error)) return false;
        entries.push_back(std::move(e));
        ++prepared.dex_files;
    }
    names.clear();
    if (!files_below(platform::join(tree, "lib"), "", names, error)) return false;
    for (const std::string& n : names) {
        ZipEntry e{"lib/" + n, {}, false};
        if (!read_bytes(platform::join(platform::join(tree, "lib"), n), e.data, error)) return false;
        entries.push_back(std::move(e));
        ++prepared.libraries;
    }
    names.clear();
    if (!files_below(platform::join(tree, "assets"), "", names, error)) return false;
    names.erase(std::remove(names.begin(), names.end(), std::string(kAssetIndex)), names.end());
    std::vector<std::string> indexed = names;
    indexed.emplace_back(kAssetIndex);
    for (const std::string& n : names) {
        ZipEntry e{"assets/" + n, {}, !stored_entry(n)};
        if (!read_bytes(platform::join(platform::join(tree, "assets"), n), e.data, error)) return false;
        entries.push_back(std::move(e));
    }
    {
        const std::string text = asset_index(indexed);
        entries.push_back(ZipEntry{"assets/" + std::string(kAssetIndex), std::vector<std::uint8_t>(text.begin(), text.end()), true});
    }
    prepared.assets = indexed.size();
    std::sort(entries.begin(), entries.end(), [](const ZipEntry& a, const ZipEntry& b) { return apk_entry_before(a.name, b.name); });
    return true;
}

bool package_apk(const ApkJob& job, const PackageInputs& prepared, ApkResult& result, std::string& error) {
    result = ApkResult{};
    result.assets = prepared.assets;
    result.libraries = prepared.libraries;
    result.dex_files = prepared.dex_files;
    const Tools& t = job.tools;
    const std::string work = platform::join(job.out, std::string(kWorkFolder));
    std::vector<std::uint8_t> zip;
    if (!write_zip(prepared.entries, zip, error)) return false;
    const std::string unaligned = platform::join(work, "unaligned.apk"), aligned = platform::join(work, "aligned.apk");
    if (!platform::write_file(unaligned, zip)) { error = "cannot write " + unaligned; return false; }
    if (!run("zipalign", t, t.zipalign, {"-P", "16", "-f", "4", unaligned, aligned}, error)) return false;
    result.apk = platform::join(job.out, job.apk_name);
    codesign::Request r;
    r.path = aligned;
    r.out = result.apk;
    r.kind = codesign::Kind::AndroidPackage;
    r.identity = job.signing.release() ? "keystore:" + job.signing.keystore : std::string(codesign::kDebugKey);
    r.android = {job.signing.alias, {job.signing.password_env, job.signing.password_file}, {}, kMinSdk, t.java, t.apksigner_jar, t.keytool, {}};
    codesign::Report report;
    if (!codesign::sign(r, report, error)) return false;
    result.key.assign(report.mode == codesign::Mode::Release ? "release" : "debug");
    // the two unsigned zips are the APK's size twice over
    (void)platform::remove_file(unaligned);
    (void)platform::remove_file(aligned);
    platform::FileInfo info;
    if (!platform::stat(result.apk, info)) { error = "apksigner wrote no " + result.apk; return false; }
    result.size = info.size;
    return job.bundle.bundletool.empty() || package_bundle(job, prepared, result.bundle, error);
}

}  // namespace jage::build::android
