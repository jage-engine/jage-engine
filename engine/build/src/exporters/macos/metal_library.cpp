// jage build's Metal libraries (manual 28, "Metal libraries").
#include "jage/build/metal_library.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>

#include "../../json_members.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::build {
namespace {

constexpr std::string_view kComponent = "xcodebuild -downloadComponent MetalToolchain";
constexpr std::string_view kXcode = "install Xcode from the App Store, open it once, run sudo xcode-select -s /Applications/Xcode.app, then xcodebuild -downloadComponent MetalToolchain";

std::string first_line(const std::string& text) {
    std::string line = text.substr(0, text.find('\n'));
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line;
}

// The compiler's first lines, where clang names the error that caused the rest.
std::string head(const std::string& text) {
    std::size_t end = 0;
    for (int lines = 0; lines < 12; ++lines) {
        const std::size_t e = text.find('\n', end);
        if (e == std::string::npos) { end = text.size(); break; }
        end = e + 1;
    }
    std::string h = text.substr(0, std::min(end, std::size_t{2000}));
    return h.size() < text.size() ? h + "\n..." : h;
}

struct Work {
    const MetalToolchain* toolchain = nullptr;
    std::vector<std::string> arguments;
    std::span<const std::span<const std::uint8_t>> sources;
    std::span<const std::string> names;
    std::vector<std::size_t> queued;
    std::vector<std::string> keys;
    std::string cache, scratch;
    std::vector<std::vector<std::uint8_t>>* libraries = nullptr;
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex mutex;
    std::string error;
};

void compile_one(Work& w, std::size_t i) {
    const std::string in = platform::join(w.scratch, std::to_string(i) + ".metal");
    const std::string out = platform::join(w.scratch, std::to_string(i) + ".metallib");
    std::string failure;
    if (!platform::write_file(in, w.sources[i])) failure = "cannot write " + in;
    if (failure.empty()) {
        std::vector<std::string> args(w.arguments);
        args.insert(args.end(), {in, "-o", out});
        std::vector<std::string_view> views(args.begin(), args.end());
        platform::ProcessResult pr;
        if (!platform::run_tied(platform::ProgramClass::Toolchain, w.toolchain->metal, views, pr)) failure = "cannot start " + w.toolchain->metal;
        else if (pr.exit_code != 0) failure = "the Metal compiler failed (exit code " + std::to_string(pr.exit_code) + "):\n" + head(pr.stderr_text + pr.stdout_text);
    }
    std::vector<std::uint8_t> library;
    if (failure.empty() && (!platform::read_file(out, library) || !rhi::is_metal_library(library))) failure = "the Metal compiler wrote no whole library";
    if (failure.empty() && !platform::write_file(platform::join(w.cache, w.keys[i]), library)) failure = "cannot write the library into " + w.cache;
    (void)platform::remove_file(in);
    (void)platform::remove_file(out);
    std::lock_guard lock(w.mutex);
    if (!failure.empty()) {
        if (w.error.empty()) w.error = "the Metal library of " + w.names[i] + ": " + failure;
        w.failed.store(true);
        return;
    }
    (*w.libraries)[i] = std::move(library);
}

void worker(void* p) {
    Work& w = *static_cast<Work*>(p);
    for (std::size_t n = w.next.fetch_add(1); n < w.queued.size() && !w.failed.load(); n = w.next.fetch_add(1)) compile_one(w, w.queued[n]);
}

constexpr std::string_view kLibraryEnd = ".metallib";
// <key>.metallib, a library of a cache.
bool is_library_name(std::string_view name) { return name.size() == 64 + kLibraryEnd.size() && name.ends_with(kLibraryEnd) && name.find_first_not_of("0123456789abcdef") == 64; }

}  // namespace

bool developer_folder(std::string& folder) {
    const std::string_view print[] = {"-p"};
    platform::ProcessResult pr;
    folder.clear();
    if (!platform::run_process(platform::ProgramClass::Toolchain, "/usr/bin/xcode-select", print, pr) || pr.exit_code != 0) return false;
    folder = first_line(pr.stdout_text);
    return !folder.empty();
}

bool has_developer_tool(std::string_view tool) {
    std::string folder;
    return developer_folder(folder) && platform::exists(platform::join(platform::join(folder, "usr/bin"), tool));
}

bool write_metal_libraries(const std::map<std::string, std::vector<std::uint8_t>, std::less<>>& made, std::string_view identity, std::string_view out, std::string& error) {
    const std::string to(out);
    if (!platform::create_directories(to)) { error = "cannot create " + to; return false; }
    MetalSet set;
    set.identity = std::string(identity);
    core::ChunkStore store;
    for (const auto& [key, bytes] : made) {
        if (!rhi::is_metal_library(bytes)) { error = "no whole library " + key; return false; }
        set.libraries.emplace(key, MetalSetLibrary{core::sha256(bytes), store.add(bytes)});
    }
    set.store_bytes = store.bytes().size();
    set.store_hash = core::sha256(store.bytes());
    if (!platform::write_file(platform::join(to, kMetalSetStore), store.bytes())) { error = "cannot write " + platform::join(to, kMetalSetStore); return false; }
    if (!platform::write_text(platform::join(to, kMetalSetFile), metal_set_text(set))) { error = "cannot write " + platform::join(to, kMetalSetFile); return false; }
    return true;
}

bool is_whole_metal_set(std::string_view folder, std::string_view identity, std::span<const std::string> keys) {
    MetalSet set;
    std::vector<std::uint8_t> store;
    std::string error;
    return read_metal_set(folder, set) && set.identity == identity && set.libraries.size() == std::set<std::string_view>(keys.begin(), keys.end()).size() &&
           std::ranges::all_of(keys, [&](const std::string& k) { return set.libraries.contains(k); }) && read_metal_set_store(set, store, error);
}

namespace {

// A set that stands in `to` already, taken back library by library: the engine's build wrote one before a package adds its own.
bool held_set(const std::string& to, std::string_view identity, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& libraries, std::string& error) {
    std::vector<platform::FileInfo> held;
    if (!platform::list_if_there(to, held)) { error = to + " cannot be read"; return false; }
    if (held.empty()) return true;
    MetalSet set;
    std::vector<std::uint8_t> store;
    if (std::any_of(held.begin(), held.end(), [](const platform::FileInfo& f) { return f.name != kMetalSetFile && f.name != kMetalSetStore; }) || !read_metal_set(to, set)) { error = to + " is not empty"; return false; }
    if (set.identity != identity) { error = to + " holds the libraries of another compiler, " + set.identity + ", and this one is " + std::string(identity); return false; }
    if (!read_metal_set_store(set, store, error)) return false;
    for (const auto& [key, library] : set.libraries)
        if (!restore_metal_library(set, store, key, libraries[key], error)) return false;
    return true;
}

}  // namespace

bool write_metal_set(std::span<const std::string> caches, std::string_view identity, std::string_view out, std::size_t& libraries, std::string& error) {
    libraries = 0;
    // by key, whatever the order of the caches: the store's bytes follow the libraries alone
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> made;
    if (!held_set(std::string(out), identity, made, error)) return false;
    for (const std::string& cache : caches) {
        const std::string from = platform::join(cache, "metal");
        std::string builds;
        if (!platform::read_text(platform::join(from, "builds.txt"), builds)) { error = "no build wrote Metal libraries into " + from; return false; }
        const std::string last = first_line(builds);
        for (std::size_t p = 0; p < last.size();) {
            const std::size_t e = std::min(last.find(' ', p), last.size());
            const std::string name = last.substr(p, e - p);
            p = e + 1;
            if (!is_library_name(name)) {
                error = platform::join(from, "builds.txt") + " names " + name + ", which is no library of the cache";
                return false;
            }
            const std::string file = platform::join(from, name);
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(file, bytes) || !rhi::is_metal_library(bytes)) { error = "no whole library " + file; return false; }
            made.insert_or_assign(name.substr(0, 64), std::move(bytes));
        }
    }
    if (made.empty()) { error = "the last builds used no Metal library"; return false; }
    if (!write_metal_libraries(made, identity, out, error)) return false;
    libraries = made.size();
    return true;
}

std::string uncompiled_shaders(const std::vector<std::string>& shaders) {
    std::string names;
    for (std::size_t n = 0; n < shaders.size() && n < 3; ++n) names += (names.empty() ? "" : ", ") + shaders[n];
    if (shaders.size() > 3) names += " and " + std::to_string(shaders.size() - 3) + " more";
    return std::to_string(shaders.size()) + (shaders.size() == 1 ? " shader of this game is" : " shaders of this game are") + " not among those the engine brings compiled (" + names + ")";
}

bool find_metal_toolchain(std::string_view xcrun, std::string_view minimum_system, MetalToolchain& out, std::string& error) {
    out = MetalToolchain{};
    out.minimum_system = std::string(minimum_system);
    const std::string lead = "a macOS client compiles its shaders to Metal libraries and this machine ";
    const std::string_view find[] = {"-f", "metal"};
    platform::ProcessResult pr;
    // a Mac without developer tools answers the system's xcrun with a window that offers them, so xcode-select is asked first
    if (std::string developer; xcrun == "/usr/bin/xcrun" && !developer_folder(developer)) {
        out.install = kXcode;
        error = lead + "has no Xcode (no developer tools): " + out.install;
        return false;
    }
    if (!platform::run_process(platform::ProgramClass::Toolchain, xcrun, find, pr)) {
        out.install = kXcode;
        error = lead + "has no " + std::string(xcrun) + ": " + out.install;
        return false;
    }
    out.metal = first_line(pr.stdout_text);
    const std::string_view version[] = {"--version"};
    platform::ProcessResult vr;
    if (pr.exit_code == 0 && !out.metal.empty() && platform::run_process(platform::ProgramClass::Toolchain, out.metal, version, vr) && vr.exit_code == 0) out.identity = first_line(vr.stdout_text);
    if (out.identity.find("metal version") == std::string::npos) {
        const std::string said = first_line(pr.stderr_text.empty() ? vr.stderr_text : pr.stderr_text);
        // only an Xcode that is there names its missing component
        const bool xcode = said.find("Metal Toolchain") != std::string::npos;
        out.install = xcode ? kComponent : kXcode;
        error = lead + (xcode ? "has Xcode without its Metal toolchain (" : "has no Xcode (") + (said.empty() ? "xcrun -f metal: exit code " + std::to_string(pr.exit_code) : said) + "): " + (xcode ? "run " : "") + out.install;
        return false;
    }
    return true;
}

bool metal_libraries(const MetalToolchain& toolchain, std::span<const std::span<const std::uint8_t>> sources, std::span<const std::string> names, std::string_view cache, unsigned threads,
                     std::vector<std::vector<std::uint8_t>>& libraries, MetalCount& count, std::string& error) {
    libraries.assign(sources.size(), {});
    count = MetalCount{};
    Work w;
    w.toolchain = &toolchain;
    w.arguments = rhi::metal_compile_arguments(toolchain.minimum_system);
    if (!toolchain.target.empty())
        for (std::string& a : w.arguments) if (a.starts_with("-mmacosx-version-min=")) a = toolchain.target;
    w.sources = sources;
    w.names = names;
    w.cache = std::string(cache);
    w.libraries = &libraries;
    const auto key_of = [&](const std::string& identity, std::size_t i) { return rhi::metal_library_key(identity, w.arguments, sources[i]); };
    const auto file_of = [&](const std::string& identity, std::size_t i) { return key_of(identity, i) + std::string(kLibraryEnd); };
    // the engine's store is read when the first source asks for one of its libraries
    std::vector<std::uint8_t> store;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        w.keys.emplace_back();
        // the engine's library first, on every machine: the same bytes whatever compiler this one has
        if (const std::string key = toolchain.shipped.folder.empty() ? std::string() : key_of(toolchain.shipped.identity, i); toolchain.shipped.libraries.contains(key)) {
            if (store.empty() && !read_metal_set_store(toolchain.shipped, store, error)) return false;
            if (!restore_metal_library(toolchain.shipped, store, key, libraries[i], error)) return false;
            ++count.shipped;
            continue;
        }
        w.keys.back() = file_of(toolchain.identity, i);
        count.files.push_back(w.keys.back());
        // an entry counts only whole: a truncated or damaged file is compiled again and replaced
        std::vector<std::uint8_t> cached;
        if (platform::read_file(platform::join(w.cache, w.keys.back()), cached) && rhi::is_metal_library(cached)) libraries[i] = std::move(cached);
        else w.queued.push_back(i);
    }
    count.libraries = sources.size();
    if (w.queued.empty()) return true;
    if (!toolchain.missing.empty()) {
        for (const std::size_t i : w.queued) count.sources.push_back(names[i]);
        if (!toolchain.keep_source) { error = uncompiled_shaders(count.sources) + ": " + toolchain.missing; return false; }
        for (const std::size_t i : w.queued) {
            libraries[i].assign(sources[i].begin(), sources[i].end());
            std::erase(count.files, w.keys[i]);
        }
        count.libraries -= count.sources.size();
        return true;
    }
    // one scratch folder per cache, emptied first: what a killed build left there goes
    w.scratch = platform::join(w.cache, "scratch");
    (void)platform::remove_directory(w.scratch);
    if (!platform::create_directories(w.scratch)) { error = "cannot create " + w.scratch; return false; }
    const unsigned wanted = threads != 0 ? threads : platform::usable_threads();
    const std::size_t workers = std::min<std::size_t>(wanted, w.queued.size());
    std::vector<platform::ThreadHandle> pool(workers > 0 ? workers - 1 : 0);
    std::size_t started = 0;
    for (platform::ThreadHandle& t : pool) {
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &worker, &w, t)) break;
        ++started;
    }
    worker(&w);
    for (std::size_t i = 0; i < started; ++i) platform::join_thread(pool[i]);
    (void)platform::remove_directory(w.scratch);
    if (!w.error.empty()) { error = w.error; return false; }
    count.compiled = w.queued.size();
    return true;
}

bool sweep_metal_cache(std::string_view cache, const std::vector<std::string>& used, std::string& error) {
    const std::string dir(cache), list = platform::join(dir, "builds.txt");
    std::vector<std::string> builds;
    std::vector<std::string> sorted(used);
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    std::string line;
    for (const std::string& f : sorted) line += (line.empty() ? "" : " ") + f;
    builds.push_back(line);
    if (std::string text; platform::read_text(list, text))
        for (std::size_t b = 0; b < text.size() && builds.size() < kMetalCacheBuilds;) {
            std::size_t e = text.find('\n', b);
            if (e == std::string::npos) e = text.size();
            builds.push_back(text.substr(b, e - b));
            b = e + 1;
        }
    std::vector<std::string> keep;
    for (const std::string& b : builds)
        for (std::size_t p = 0; p < b.size();) {
            std::size_t e = b.find(' ', p);
            if (e == std::string::npos) e = b.size();
            if (e > p) keep.push_back(b.substr(p, e - p));
            p = e + 1;
        }
    std::sort(keep.begin(), keep.end());
    std::vector<platform::FileInfo> files;
    if (platform::list_directory(dir, files))
        for (const platform::FileInfo& f : files)
            if (!f.directory && !f.link && is_library_name(f.name) && !std::binary_search(keep.begin(), keep.end(), f.name)) (void)platform::remove_file(platform::join(dir, f.name));
    std::string text;
    for (const std::string& b : builds) text += b + "\n";
    if (!platform::create_directories(dir) || !platform::write_text(list, text)) { error = "cannot write " + list; return false; }
    return true;
}

StageLibraries metal_stage_libraries(const MetalToolchain& toolchain, MetalCount& count) {
    return [&toolchain, &count](std::span<const std::span<const std::uint8_t>> sources, std::span<const std::string> names, std::string_view cache, std::vector<std::vector<std::uint8_t>>& out, std::string& error) {
        std::vector<std::size_t> which;
        std::vector<std::span<const std::uint8_t>> texts;
        std::vector<std::string> text_names;
        out.assign(sources.size(), {});
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (rhi::is_metal_library(sources[i])) { out[i].assign(sources[i].begin(), sources[i].end()); continue; }
            which.push_back(i);
            texts.push_back(sources[i]);
            text_names.push_back(names[i]);
        }
        std::vector<std::vector<std::uint8_t>> libraries;
        MetalCount made;
        if (!metal_libraries(toolchain, texts, text_names, platform::join(std::string(cache), "metal"), 0, libraries, made, error)) return false;
        for (std::size_t n = 0; n < which.size(); ++n) out[which[n]] = std::move(libraries[n]);
        count = std::move(made);
        return true;
    };
}

}  // namespace jage::build
