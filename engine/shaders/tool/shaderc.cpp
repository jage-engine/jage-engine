// jage-shaderc: compiles the canvas's shader table at build time into a compiled canvas set (manual 07, "Compiled canvas sets").
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/ui/canvas_requests.hpp"

namespace sh = jage::shaders;
namespace p = jage::platform;

namespace {

constexpr const char* kUsage = "usage: jage-shaderc canvas --target <target>... --library <dir> --out <dir> [--cache <dir>]\n";

// `path` below `root` as "a/b" ("." for the root itself); false when it lies outside
bool relative_below(const std::string& path, const std::string& root, std::string& out) {
    const std::string n = p::normalize(path), r = p::normalize(root);
    if (n == r) { out = "."; return true; }
    if (n.size() <= r.size() || n.compare(0, r.size(), r) != 0 || n[r.size()] != '/') return false;
    out = n.substr(r.size() + 1);
    return true;
}

// Removes what an earlier run wrote into `out`: its entries and its library copy, nothing else.
bool clear_set(const std::string& out) {
    std::vector<p::FileInfo> entries;
    if (!p::list_if_there(out, entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(out, e.name);
        if (e.directory && e.name == "library") { if (!p::remove_directory(path)) return false; }
        else if (!e.directory && p::extension(e.name) == ".bin" && !p::remove_file(path)) return false;
    }
    return true;
}

// The .slang files of one library folder, copied flat into the set's library under the same relative folder.
bool copy_folder(const std::string& lib, const std::string& rel, const std::string& out, std::size_t& files) {
    const std::string from = rel == "." ? lib : p::join(lib, rel);
    const std::string to = rel == "." ? p::join(out, "library") : p::join(p::join(out, "library"), rel);
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(from, entries)) { std::printf("cannot list the shader library folder %s\n", from.c_str()); return false; }
    if (!p::create_directories(to)) { std::printf("cannot create %s\n", to.c_str()); return false; }
    for (const p::FileInfo& e : entries) {
        if (e.directory || p::extension(e.name) != ".slang") continue;
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(p::join(from, e.name), bytes) || !p::write_file(p::join(to, e.name), bytes)) { std::printf("cannot copy %s into %s\n", e.name.c_str(), to.c_str()); return false; }
        ++files;
    }
    return true;
}

// The set carries the library it was compiled from, for a program without the compiler.
int compile_canvas(int argc, char** argv) {
    std::vector<sh::Target> targets;
    std::string out, library, cache;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--target" && has_value) {
            sh::Target t = sh::Target::Spirv;
            const std::string_view name = argv[++i];
            if (!sh::parse_target(name, t)) { std::printf("unknown target '%.*s'\n%s", static_cast<int>(name.size()), name.data(), kUsage); return 2; }
            if (std::find(targets.begin(), targets.end(), t) == targets.end()) targets.push_back(t);
        } else if (a == "--out" && has_value) out = argv[++i];
        else if (a == "--library" && has_value) library = argv[++i];
        else if (a == "--cache" && has_value) cache = argv[++i];
        else { std::printf("%s", kUsage); return 2; }
    }
    if (targets.empty() || out.empty() || library.empty()) { std::printf("%s", kUsage); return 2; }
    if (!sh::compiler_available()) { std::printf("this build of jage-shaderc carries no shader compiler\n"); return 1; }
    sh::set_engine_library_path(library);
    if (!cache.empty()) sh::set_cache_directory(cache);
    const std::string lib = sh::engine_library_path();
    if (!p::create_directories(out) || !clear_set(out)) { std::printf("cannot prepare %s\n", out.c_str()); return 1; }
    std::set<std::string> folders{"."};
    std::size_t entries = 0, files = 0;
    for (const sh::Target target : targets) {
        for (const sh::CompileRequest& req : jage::ui::canvas_requests(target)) {
            const sh::CompileResult r = sh::compile(req);
            if (!r.ok) { std::printf("FAIL %s %s %s: %s\n", std::string(p::file_name(req.source_path)).c_str(), req.entry.c_str(), std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str()); return 1; }
            if (!p::write_file(p::join(out, sh::key_hex(r.key) + ".bin"), sh::compiled_entry(r))) { std::printf("cannot write the entry %s into %s\n", sh::key_hex(r.key).c_str(), out.c_str()); return 1; }
            std::printf("  %s %s %s %s\n", sh::key_hex(r.key).c_str(), std::string(sh::target_name(target)).c_str(), req.entry.c_str(), std::string(sh::stage_name(req.stage)).c_str());
            ++entries;
            std::string rel;
            for (const std::string& folder : req.search_paths) {
                if (!relative_below(folder, lib, rel)) { std::printf("the search folder %s lies outside the shader library %s\n", folder.c_str(), lib.c_str()); return 1; }
                folders.insert(rel);
            }
            if (!relative_below(std::string(p::parent_path(req.source_path)), lib, rel)) { std::printf("%s lies outside the shader library %s\n", req.source_path.c_str(), lib.c_str()); return 1; }
            folders.insert(rel);
        }
    }
    for (const std::string& rel : folders)
        if (!copy_folder(lib, rel, out, files)) return 1;
    std::printf("%zu entries and %zu library files into %s\n", entries, files, out.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc >= 2 && std::string_view(argv[1]) == "canvas") {
        const int rc = compile_canvas(argc, argv);
        sh::shutdown();
        return rc;
    }
    std::printf("%s", kUsage);
    return 2;
}
