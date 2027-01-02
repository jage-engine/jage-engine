#include "jage/shaders/compiler.hpp"
#include "jage/shaders/library_filter.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend.hpp"
#include "pipeline_digest.hpp"
#include "request_index.hpp"
#include "roots.hpp"
#include "jage/core/bounds.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/core/work.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/shared_cache.hpp"

namespace jage::shaders {
namespace {

std::mutex g_mutex;
std::string g_cache_dir;
bool g_cache_dir_explicit = false;
bool g_cache_max_set = false;
std::uint64_t g_cache_max_bytes = kDefaultCacheMaxBytes;
std::mutex g_trim_state_mutex;
std::string g_trim_dir;
bool g_trim_known = false;
std::uint64_t g_trim_estimated_bytes = 0;
std::uint64_t g_trim_writes = 0;
std::atomic<std::uint64_t> g_trim_scans{0};
std::mutex g_trim_exec_mutex;
std::mutex g_touched_mutex;
std::unordered_set<std::uint64_t> g_touched_keys;
constexpr std::int64_t kStaleCacheTempNs = 3600LL * 1'000'000'000LL;
constexpr std::uint64_t kTrimRescanInterval = 256;
std::string g_default_profile{core::platform_descriptor::kShaderProfile};  // the descriptor's SHADER_PROFILE
std::atomic<bool> g_metal_barycentrics{true};
std::atomic<bool> g_metal_quad_guard{false};
std::map<std::string, std::string, std::less<>> g_platform_libraries;  // profile -> directory
std::mutex g_missing_mutex;
std::set<std::string> g_missing;  // request lines recorded in missing.txt: the file's earlier lines plus this process's (cache-only builds)
std::set<std::uint64_t> g_missed_keys;  // the keys this process reported as missing: each is logged and handed to the handler once
std::shared_ptr<const platform::ResolvedRoot> g_project_root;  // project shaders are recorded relative to it ("project:")
std::string project_given() { return g_project_root != nullptr ? g_project_root->as_given() : std::string(); }
std::vector<std::pair<std::string, std::shared_ptr<const platform::ResolvedRoot>>> g_path_maps;  // recorded prefix -> local directory

const char* const kStageNames[] = {"vertex", "fragment", "compute", "task", "mesh"};
constexpr std::uint32_t kCacheMagic = 0x54534656u;  // the entry form with the textures' kinds; an entry of the form before is compiled again
constexpr std::uint32_t kFailedMagic = 0x46534656u;  // a request whose compile failed when the game was built
constexpr std::uint32_t kUncheckedMagic = 0x55534656u;  // code whose uniformity check is still to come, in a file of its own
constexpr std::string_view kUncheckedEnding = ".unchecked";
constexpr std::uint32_t kDxcMagic = 0x43584456u;  // the end of a cached dxil entry that names the DXC library that made it
std::string g_precompiled_dir;  // a built game's shader pack, read before the cache
std::string g_shipped_dir;      // the engine's own compiled shaders, read after the cache; empty: beside the program
std::atomic<std::uint64_t> g_shipped_hits{0};
std::mutex g_unwritten_mutex;
std::set<std::string> g_unwritten;  // the files of the cache's entries that did not get there
std::atomic<SharedStore*> g_shared_store{nullptr};
std::atomic<std::uint64_t> g_shared_hits{0}, g_shared_misses{0}, g_shared_refused{0}, g_shared_stored{0};
std::mutex g_log_mutex;
std::string g_request_log;
std::set<std::pair<std::uint64_t, std::string>> g_logged;
std::atomic<std::uint64_t> g_cache_misses{0};
std::atomic<std::uint64_t> g_compiled_here{0};
MissHandler g_miss_handler = nullptr;
void* g_miss_user = nullptr;
constexpr const char* kPipelineVersion = "reflection:9 uniformity:2 invariance:1";  // the reflection, uniformity and invariant position pass versions are part of the derivation key
constexpr const char* kVulkanVersion = "spirv:1.3 vulkan-layout:2 validated";  // what the Spirv target's code is, part of its key
constexpr const char* kMetalFragmentVersion = "metal-quad:2";  // Metal fragment per-triangle quad guard, part of its key
constexpr const char* kMetalFragmentNoBaryVersion = "metal-quad:off";  // Metal fragment without [[barycentric_coord]] (Apple6 / no-barycentrics profile)
constexpr const char* kMetalViaSpirvVersion = "argument-buffers:tier2 unsized-tables:device";  // what the MetalViaSpirv target's translation is, part of its key
constexpr const char* kMetalCentroidVersion = "1";  // the centroid inputs Slang writes at the centre in Metal, part of the key of a source that names one
constexpr const char* kGlslEsVersion = "glsl-es:310 slots:9";  // what the GlslEs target's code is, part of its key
constexpr const char* kGlslEsIndexedVersion = "indexed:4 head:310+gpu_shader5";  // what the indexed form adds to it, part of its key
constexpr const char* kWgslVersion = "wgsl:slots-separate:2 io-repair:1 vertex-inputs:1 derivative-uniformity:off ladder:if-chain select-fold:2 pass-textures:1 split:wgsl";  // what the Wgsl target's code is, part of its key
// what every key starts with, and its name in the list of a key's inputs
constexpr std::pair<std::string_view, std::string_view> kKeyStart[] = {{"compiler", JAGE_SLANG_VERSION_TEXT}, {"session", "layout:column-major lines:debug-only"}, {"pipeline", kPipelineVersion}};
// Each target's row (core/shader_targets.inc) when its keys left it out: another row is in the key, dxil's always.
constexpr std::string_view kUnkeyedRows[] = {"SLANG_SPIRV spirv_1_3 010000", "SLANG_METAL sm_6_6 100000", "SLANG_SPIRV spirv_1_5 001000", "", "SLANG_HLSL sm_6_6 000100",
                                              "SLANG_GLSL glsl_450 000000", "SLANG_WGSL sm_6_6 000000", "SLANG_SPIRV spirv_1_3 000010", "SLANG_SPIRV spirv_1_3 000011"};
static_assert(std::size(kUnkeyedRows) == targets().size(), "a new target's row is always in its key: add an empty line");

// What a target's row tells the compile: Slang's target and profile, and the row's rules.
std::string target_row(const TargetInfo& t) {
    std::string row = std::string(t.slang_target) + " " + std::string(t.slang_profile) + " ";
    for (const bool rule : {t.native_handles, t.vulkan_layout, t.spirv_to_metal, t.uav_slot_offset, t.spirv_to_glsl_es, t.indexed_slots}) row += rule ? '1' : '0';
    if (t.camera_depth_reversed) row += " reversed-camera-depth";
    return row;
}

// The row as a key holds it; empty: the target's keys leave it out.
std::string keyed_row(const TargetInfo& t) {
    std::string row = target_row(t);
    return row == kUnkeyedRows[static_cast<std::size_t>(t.target)] ? std::string() : row;
}

// Defines every compile carries besides the request's: bindless table path, native-id vs heap-index handles.
std::vector<std::string> effective_defines(const CompileRequest& req, Target target, const ProfileRules& rules, bool platform_library) {
    std::vector<std::string> d = req.defines;
    d.push_back(std::string("JAGE_BINDLESS_CONSTANT_TABLE=") + (rules.bindless_table == BindlessTable::ConstantBuffer ? "1" : "0"));
    d.push_back(std::string("JAGE_BINDLESS_NATIVE_HANDLES=") + (target_info(target).native_handles ? "1" : "0"));
    d.push_back(std::string("JAGE_PROFILE_LOW=") + (rules.low_variant ? "1" : "0"));
    d.push_back(std::string("JAGE_SHADOW_PENUMBRA=") + (rules.shadow_penumbra ? "1" : "0"));
    d.push_back(std::string("JAGE_BINDLESS_PLATFORM_FETCH=") + (platform_library ? "1" : "0"));
    d.push_back(std::string("JAGE_VULKAN_BINDINGS=") + (target_info(target).vulkan_layout ? "1" : "0"));
    d.push_back(std::string("JAGE_BINDLESS_SLOTS=") + (rules.bindless_table == BindlessTable::Slots ? "1" : "0"));
    // WebGPU reads storage buffers in every stage and takes no array of textures: its units are bindings of their own
    d.push_back(std::string("JAGE_RECORD_TEXTURES=") + (rules.bindless_table == BindlessTable::Slots && target != Target::Wgsl ? "1" : "0"));
    d.push_back(std::string("JAGE_SLOT_SEPARATE=") + (rules.bindless_table == BindlessTable::Slots && target == Target::Wgsl ? "1" : "0"));
    d.push_back(std::string("JAGE_TARGET_WGSL=") + (target == Target::Wgsl ? "1" : "0"));
    d.push_back(std::string("JAGE_GLSL_ES_COMPUTE=") + (target_info(target).spirv_to_glsl_es && req.stage == Stage::Compute ? "1" : "0"));
    d.emplace_back(target_info(target).camera_depth_reversed ? "JAGE_REVERSED_CAMERA_DEPTH=1" : "JAGE_REVERSED_CAMERA_DEPTH=0");
    d.push_back(std::string("JAGE_SLOT_INDEXED=") + (target_info(target).indexed_slots ? "1" : "0"));
    return d;
}

// The defines of the slots form's split: the counts a family's source declares, read by the table modules.
void add_slot_split(std::vector<std::string>& d, const SlotSplit& split) {
    d.push_back("JAGE_SLOT_SPLIT_2D=" + std::to_string(split.tex2d));
    d.push_back("JAGE_SLOT_SPLIT_CUBE=" + std::to_string(split.cube));
    d.push_back("JAGE_SLOT_SPLIT_ARRAY=" + std::to_string(split.array));
    d.push_back("JAGE_SLOT_SPLIT_3D=" + std::to_string(split.volume));
}

// A read of a sampler type the split gives no units: the slots form declares no ladder for it (manual 07, "Texture slots").
void add_missing_units(const CompileRequest& req, const SlotSplit& split, CompileResult& r) {
    struct Type { std::string_view prefixes[9]; std::uint32_t SlotSplit::*field; const char* noun; const char* define; };
    static constexpr Type kTypes[] = {
        {{"sample_bindless_array", "sample_bindless_layer", "load_bindless_array"}, &SlotSplit::array, "a texture array", "JAGE_SLOTS_ARRAY"},
        {{"sample_bindless_3d", "load_bindless_3d"}, &SlotSplit::volume, "a 3D texture", "JAGE_SLOTS_3D"},
        {{"sample_bindless_cube"}, &SlotSplit::cube, "a cube texture", "JAGE_SLOTS_CUBE"},
        {{"sample_bindless", "load_bindless", "size_bindless", "gather_bindless", "lod_bindless", "bindless_texture_ref", "bindless_sampler_ref", "BindlessTexture2D", "BindlessSampler"}, &SlotSplit::tex2d, "a 2D texture", "JAGE_SLOTS_2D"}};
    bool named[std::size(kTypes)] = {};
    constexpr std::string_view kUndefined = "undefined identifier '";
    for (std::size_t at = r.diagnostics.find(kUndefined); at != std::string::npos; at = r.diagnostics.find(kUndefined, at + 1)) {
        const std::size_t begin = at + kUndefined.size(), end = r.diagnostics.find('\'', begin);
        if (end == std::string::npos) break;
        const std::string_view id = std::string_view(r.diagnostics).substr(begin, end - begin);
        for (std::size_t t = 0; t < std::size(kTypes); ++t) {
            bool match = false;
            for (const std::string_view prefix : kTypes[t].prefixes) match = match || (!prefix.empty() && id.starts_with(prefix));
            if (!match) continue;
            if (split.*kTypes[t].field == 0) named[t] = true;
            break;
        }
    }
    for (std::size_t t = 0; t < std::size(kTypes); ++t)
        if (named[t]) r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " reads " + kTypes[t].noun + " without units: declare #define " + kTypes[t].define +
                                       " <n> in the family's source (manual 07, \"Texture slots\")\n";
}

std::string platform_library_locked(std::string_view profile) {
    const auto it = g_platform_libraries.find(profile);
    return it == g_platform_libraries.end() ? std::string() : it->second;
}

// The platform library's module texts, in name order, for the derivation key.
std::uint64_t platform_library_key(const std::string& dir) {
    std::uint64_t key = core::fnv1a64("platform-library");
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(dir, files)) return core::hash_combine(key, core::fnv1a64("unreadable"));
    for (const platform::FileInfo& f : files) {
        if (f.directory || platform::extension(f.name) != ".slang") continue;
        std::string text;
        if (!platform::read_text(platform::join(dir, f.name), text)) continue;
        key = core::hash_combine(core::hash_combine(key, core::fnv1a64(f.name)), core::fnv1a64(text));
    }
    return key;
}

// The folder of a file in the key's one spelling: normalized, "." for the current folder.
std::string folder_of(std::string_view file) { return platform::normalize(platform::parent_path(platform::normalize(file))); }

bool ends_with_nocase(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    for (std::size_t i = 0; i < suffix.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(s[s.size() - suffix.size() + i])) != std::tolower(static_cast<unsigned char>(suffix[i]))) return false;
    return true;
}

// Slang's file name for a module name; the second spelling writes _ as -.
std::string module_file_name(const std::string& name, bool dash) {
    if (ends_with_nocase(name, ".slang") || name.ends_with(".md")) return name;
    std::string s = name;
    if (dash) for (char& c : s) if (c == '_') c = '-';
    return s + ".slang";
}

// The precompiled form of a module file name.
std::string binary_module_file_name(std::string file) {
    if (file.ends_with(".md")) file.resize(file.size() - 3);
    const std::size_t slash = file.find_last_of("/\\"), dot = file.rfind('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) file.resize(dot);
    return file + ".slang-module";
}

struct ModuleFiles {
    std::vector<std::string> binary;  // Slang reads these before any source
    std::vector<std::string> source;
};

// Every file name Slang tries for a module; the caller searches each in every folder. Only an import has a precompiled form.
ModuleFiles module_files(const std::string& name, bool binary_form) {
    const std::string plain = module_file_name(name, false), dashed = module_file_name(name, true);
    ModuleFiles f;
    auto add = [](std::vector<std::string>& v, std::string s) { if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(std::move(s)); };
    for (const std::string& s : {plain, dashed, plain + ".md", dashed + ".md"}) {
        if (binary_form) add(f.binary, binary_module_file_name(s));
        add(f.source, s);
    }
    return f;
}

bool blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// The index of the first character at or after `i` that is no blank and no comment; a directive ends at a line break and at a `//` comment, a declaration does not.
std::size_t skip_blanks_and_comments(const std::string& text, std::size_t i, bool across_lines) {
    while (i < text.size()) {
        if (across_lines ? blank(text[i]) : (text[i] == ' ' || text[i] == '\t')) { ++i; continue; }
        if (text.compare(i, 2, "/*") == 0) {
            const std::size_t close = text.find("*/", i + 2);
            if (close == std::string::npos) return text.size();
            i = close + 2;
            continue;
        }
        if (across_lines && text.compare(i, 2, "//") == 0) {
            const std::size_t nl = text.find('\n', i);
            i = nl == std::string::npos ? text.size() : nl + 1;
            continue;
        }
        break;
    }
    return i;
}

// A path Slang takes as written: from a root, or with a drive letter.
bool is_absolute_path(std::string_view p) { return platform::is_absolute(p) || platform::is_absolute(p, platform::PathForm::Windows); }

struct ModuleReference {
    std::string name;  // as Slang names the module: the dots of `a.b` are `/`, a quoted path stays as written
    bool import_form;  // `import` may read a precompiled module, `__include` reads source files only
};

// The `import a.b;`, `import "path";` and `__include` declarations of `text`: the imports first, each group in text order.
std::vector<ModuleReference> module_references(const std::string& text) {
    std::vector<ModuleReference> out;
    for (const bool import_form : {true, false}) {
        const std::string_view keyword = import_form ? "import" : "__include";
        for (std::size_t pos = text.find(keyword); pos != std::string::npos; pos = text.find(keyword, pos + 1)) {
            std::size_t i = pos + keyword.size();
            if (i >= text.size() || !(blank(text[i]) || text[i] == '"' || text[i] == '/')) continue;
            i = skip_blanks_and_comments(text, i, true);
            if (i >= text.size()) continue;
            if (text[i] == '"') {
                const std::size_t close = text.find('"', i + 1);
                if (close != std::string::npos) out.push_back({text.substr(i + 1, close - i - 1), import_form});
                continue;
            }
            std::string name;
            bool closed = false;
            while (i < text.size()) {
                const std::size_t next = skip_blanks_and_comments(text, i, true);
                if (next != i) { i = next; continue; }
                if (text[i] == ';') { closed = true; break; }
                name += text[i] == '.' ? '/' : text[i];
                ++i;
            }
            if (closed && !name.empty()) out.push_back({std::move(name), import_form});
        }
    }
    return out;
}

struct IncludeReference {
    std::string name;
    bool system;  // #include <...>: Slang looks in the search folders only, never beside the including file
};

// The `#include "..."` and `#include <...>` directives of `text` in text order.
std::vector<IncludeReference> include_references(const std::string& text) {
    std::vector<IncludeReference> out;
    for (std::size_t pos = text.find('#'); pos != std::string::npos; pos = text.find('#', pos + 1)) {
        std::size_t i = skip_blanks_and_comments(text, pos + 1, false);
        if (!std::string_view(text).substr(i).starts_with("include")) continue;
        i = skip_blanks_and_comments(text, i + 7, false);
        if (i >= text.size() || (text[i] != '"' && text[i] != '<')) continue;
        const bool system = text[i] == '<';
        std::string name;
        bool closed = false;
        for (std::size_t k = i + 1; k < text.size() && text[k] != '\n' && !closed;) {
            if (system) {  // Slang joins the tokens of an angle include and drops the comments between them
                const std::size_t next = skip_blanks_and_comments(text, k, false);
                if (next != k) { k = next; continue; }
                if (text[k] == '\r') { ++k; continue; }
            }
            if (text[k] == (system ? '>' : '"')) closed = true;
            else name += text[k++];
        }
        if (closed) out.push_back({std::move(name), system});
    }
    return out;
}

constexpr std::int64_t kTextSettledNs = 2'000'000'000;  // a file written this recently can change again under the same stamp

bool shader_stamp_settled(std::int64_t modified_ns) noexcept {
    const std::int64_t wall = platform::wall_ns();
    return modified_ns < wall && static_cast<std::uint64_t>(wall) - static_cast<std::uint64_t>(modified_ns) > static_cast<std::uint64_t>(kTextSettledNs);
}

// A path the key scan looked at: a settled probe trusts size and time, an unsettled one compares its content hash.
struct Probe {
    std::string path;
    bool found = false, directory = false, settled = false, has_hash = false;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    core::Sha256 hash;
};

Probe probe_of(const std::string& path) {
    Probe p;
    p.path = path;
    platform::FileInfo info;
    if (platform::stat(path, info)) {
        p.found = true;
        p.directory = info.directory;
        p.size = info.size;
        p.modified_ns = info.modified_ns;
    }
    return p;
}

// While one lives, an MCP call's thread reaches the folder of `path` when that is one the engine writes generated sources to.
class GeneratedSource {
public:
    explicit GeneratedSource(std::string_view path) {
        if (!platform::confined()) return;
        const std::string dir = platform::normalize(platform::parent_path(path));
        for (const char* made : {"shadergraph", "vfx"})
            if (dir == platform::normalize(platform::join(cache_directory(), made))) { own_folder_.emplace(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{}); return; }
    }
private:
    std::optional<platform::EngineRootAccess> own_folder_;
};

// Whether `path` lies below a root: a look alone, so the folder of generated sources is asked also by a call that reads nothing there.
bool below_roots(const ShaderRoots& roots, const std::string& path) {
    const GeneratedSource generated(path);
    return roots.holds(path);
}

bool same_probe(const Probe& p) {
    const GeneratedSource generated(p.path);
    const Probe now = probe_of(p.path);
    if (now.found != p.found || now.directory != p.directory) return false;
    if (!p.found || p.directory) return true;
    if (now.size != p.size || now.modified_ns != p.modified_ns) return false;
    if (p.settled) return true;
    if (!p.has_hash) return false;
    std::string text;
    return platform::read_text(p.path, text) && core::sha256(text) == p.hash;
}

// The texts of shader files by path and stamp: the entries of a start import the same few modules, each read and hashed once.
struct ReadText {
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    std::shared_ptr<const std::string> text;
};
std::mutex g_texts_mutex;
std::map<std::string, ReadText> g_texts;
std::size_t g_texts_bytes = 0;
constexpr std::size_t kTextsMaxBytes = std::size_t{32} << 20;

bool probed_read(Probe& stamp, std::string& text) {
    if (!stamp.found || stamp.directory) return false;
    const std::string& path = stamp.path;
    const bool settled = shader_stamp_settled(stamp.modified_ns);
    if (settled) {
        std::shared_ptr<const std::string> kept;
        {
            std::lock_guard lock(g_texts_mutex);
            const auto it = g_texts.find(path);
            if (it != g_texts.end() && it->second.size == stamp.size && it->second.modified_ns == stamp.modified_ns) kept = it->second.text;
        }
        if (kept != nullptr) { text = *kept; stamp.settled = true; return true; }
    }
    if (!platform::read_text(path, text)) return false;
    if (settled && text.size() == stamp.size) {
        auto kept = std::make_shared<const std::string>(text);
        std::lock_guard lock(g_texts_mutex);
        if (g_texts_bytes + text.size() > kTextsMaxBytes) { g_texts.clear(); g_texts_bytes = 0; }
        ReadText& slot = g_texts[path];
        if (slot.text != nullptr) g_texts_bytes -= slot.text->size();
        slot = ReadText{stamp.size, stamp.modified_ns, std::move(kept)};
        g_texts_bytes += text.size();
        stamp.settled = true;
    } else {
        stamp.settled = false;
        stamp.hash = core::sha256(text);
        stamp.has_hash = true;
    }
    return true;
}

// The refusal of a reference whose file would lie outside the roots; it names the reference as written and no file.
std::string outside_roots(std::string_view kind, std::string_view name, bool project) {
    return "error: " + std::string(kind) + " \"" + std::string(name) + "\" is outside the shader roots: a shader reads only below the engine's shader library, its own folder and its search folders" + (project ? " and the project" : "") + " (manual 07, \"Shader roots\")";
}

// The search folders of a compile in one spelling: the request's, the source's folder, the engine library and the platform library.
std::vector<std::string> search_folders(const std::vector<std::string>& search_paths, std::string_view source_path, const std::string& platform_dir) {
    std::vector<std::string> search;
    for (const std::string& s : search_paths) search.push_back(platform::normalize(s));
    search.push_back(folder_of(source_path));
    search.push_back(platform::normalize(engine_library_path()));
    if (!platform_dir.empty()) search.push_back(platform::normalize(platform_dir));
    return search;
}

// The roots of a compile: its search folders and the project, when one is set.
ShaderRoots compile_roots(const std::vector<std::string>& search, const std::string& project) {
    std::vector<std::string> folders = search;
    folders.push_back(project);
    return ShaderRoots(folders, !project.empty());
}

// The folders a compile's own source may lie in: not its folder, which would let any file name its own root.
ShaderRoots source_roots(const std::vector<std::string>& search_paths, const std::string& platform_dir, const std::string& project) {
    std::vector<std::string> folders = search_paths;
    folders.push_back(engine_library_path());
    folders.push_back(platform_dir);
    folders.push_back(platform::join(cache_directory(), "shadergraph"));
    folders.push_back(platform::join(cache_directory(), "vfx"));
    folders.push_back(project);
    return ShaderRoots(folders, !project.empty());
}

struct KeyScan {
    std::uint64_t key = 0;
    std::string error;
    std::map<std::string, std::string> texts;
    std::vector<std::string> seen;
    std::vector<Probe> probes;
    std::unordered_map<std::string, std::size_t> paths;
    struct Reference { std::string name, path; };  // as the text writes it, and the file it finds
    std::vector<Reference> references;             // in reading order; a repeated one names the first by its place

    bool first(const std::string& id) {
        const auto it = std::find(seen.begin(), seen.end(), id);
        if (it != seen.end()) { references.push_back({"again " + std::to_string(it - seen.begin()), {}}); return false; }
        seen.push_back(id);
        return true;
    }

    // Keep the first stamp, including a miss, for this walk only.
    struct Candidate { Probe* stamp; bool repeated; };
    Candidate candidate(const std::string& path, const ShaderRoots& roots, bool& refused) {
        if (const auto it = paths.find(path); it != paths.end()) return {&probes[it->second], true};
        if (!below_roots(roots, path)) { refused = true; return {nullptr, false}; }
        paths.emplace(path, probes.size());
        probes.push_back(probe_of(path));
        return {&probes.back(), false};
    }

    bool read(const std::string& path, const ShaderRoots& roots, bool& refused, std::string& text) {
        const auto [stamp, repeated] = candidate(path, roots, refused);
        if (stamp == nullptr || !stamp->found || stamp->directory) return false;
        if (repeated) {
            const auto it = texts.find(path);
            if (it != texts.end()) { text = it->second; return true; }
        }
        return probed_read(*stamp, text);
    }
};

// The file an include finds: an absolute path as written, else beside the including file (quoted form only), then each search folder in order; a place outside the roots is skipped and sets `refused`.
bool find_include(const IncludeReference& inc, const std::string& dir, const std::vector<std::string>& search, const ShaderRoots& roots, std::string& file, std::string& text, bool& refused, KeyScan* scan = nullptr) {
    auto try_read = [&](const std::string& candidate) {
        file = candidate;
        if (scan != nullptr) return scan->read(file, roots, refused, text);
        if (!below_roots(roots, file)) { refused = true; return false; }
        Probe stamp = probe_of(file);
        return probed_read(stamp, text);
    };
    if (is_absolute_path(inc.name)) return try_read(platform::normalize(inc.name));
    if (!inc.system && try_read(platform::normalize(platform::join(dir, inc.name)))) return true;
    for (const std::string& d : search)
        if (try_read(platform::normalize(platform::join(d, inc.name)))) return true;
    return false;
}

// Hashes every module `text` imports and every file it includes, each once; `dir` is the folder of `text`.
void hash_imports(const std::string& text, const std::string& dir, const std::vector<std::string>& search, const ShaderRoots& roots, KeyScan& scan) {
    for (const ModuleReference& m : module_references(text)) {
        if (!scan.error.empty()) return;
        const bool beside = std::find(search.begin(), search.end(), dir) == search.end();  // a folder that is no search entry holds modules of its own
        const std::string id = std::string(m.import_form ? "" : "__include ") + (beside ? m.name + "@" + dir : m.name);
        if (!scan.first(id)) continue;
        std::vector<std::string> dirs = search;
        if (beside) dirs.push_back(dir);
        if (is_absolute_path(m.name)) dirs = {std::string()};
        const ModuleFiles files = module_files(m.name, m.import_form);
        bool refused = false, found = false;
        for (const std::string& candidate : files.binary) {
            for (const std::string& d : dirs) {
                const std::string file = platform::join(d, candidate);
                const Probe* stamp = scan.candidate(file, roots, refused).stamp;
                if (stamp == nullptr || !stamp->found || stamp->directory) continue;
                scan.error = "error: the shader module '" + m.name + "' has a precompiled form, " + file + ", which Slang reads before any source; the derivation key cannot see the modules a .slang-module imports, so the engine refuses it: delete the file or ship the .slang source";
                return;
            }
        }
        for (const std::string& candidate : files.source) {
            for (const std::string& d : dirs) {
                std::string imported;
                const std::string file = platform::join(d, candidate);
                if (!scan.read(file, roots, refused, imported)) continue;
                found = true;
                scan.key = core::hash_combine(scan.key, core::fnv1a64(imported));
                const auto& [path, kept] = *scan.texts.try_emplace(platform::normalize(file), std::move(imported)).first;
                scan.references.push_back({(m.import_form ? "import " : "__include ") + candidate, path});
                hash_imports(kept, folder_of(file), search, roots, scan);
                if (!scan.error.empty()) return;
            }
        }
        if (refused && !found) { scan.error = outside_roots(m.import_form ? "import" : "__include", m.name, roots.project()); return; }
    }
    for (const IncludeReference& inc : include_references(text)) {
        if (!scan.error.empty()) return;
        std::string file, included;
        bool refused = false;
        if (!find_include(inc, dir, search, roots, file, included, refused, &scan)) {
            if (refused) { scan.error = outside_roots("include", inc.name, roots.project()); return; }
            continue;
        }
        const std::string id = "#include " + file;
        if (!scan.first(id)) continue;
        scan.key = core::hash_combine(scan.key, core::fnv1a64(included));
        const std::string& kept = scan.texts.try_emplace(file, std::move(included)).first->second;
        scan.references.push_back({(inc.system ? "#include <" : "#include ") + inc.name, file});
        hash_imports(kept, folder_of(file), search, roots, scan);
    }
}

// Reads the source and every module it imports or includes, transitively, so the derivation key tracks all dependencies; false when the source is unreadable (no error) or a module is refused (`scan.error`).
bool source_key(const std::string& path, const std::vector<std::string>& search, const ShaderRoots& roots, std::string& main_text, KeyScan& scan) {
    JAGE_PROFILE_ZONE("shader-source-scan", "shaders");
    scan.key = core::fnv1a64(kKeyStart[0].second);
    for (std::size_t i = 1; i < std::size(kKeyStart); ++i) scan.key = core::hash_combine(scan.key, core::fnv1a64(kKeyStart[i].second));
    scan.paths.emplace(path, scan.probes.size());
    {
        const GeneratedSource generated(path);
        scan.probes.push_back(probe_of(path));
        if (!probed_read(scan.probes.back(), main_text)) return false;
    }
    scan.key = core::hash_combine(scan.key, core::fnv1a64(main_text));
    scan.references.push_back({"main", scan.texts.try_emplace(platform::normalize(path), main_text).first->first});
    hash_imports(main_text, folder_of(path), search, roots, scan);
    return scan.error.empty();
}

// A file the key read, named below its deepest search folder, never by a machine's path.
std::string portable_name(const std::string& path, const std::vector<std::string>& search) {
    std::string shown(platform::file_name(path));
    std::size_t deepest = 0;
    for (const std::string& folder : search)
        if (folder.size() > deepest && path.size() > folder.size() + 1 && path.starts_with(folder) && path[folder.size()] == '/') {
            deepest = folder.size();
            shown = path.substr(folder.size() + 1);
        }
    return shown;
}

// A compile's warnings as the cache keeps them, every file by its portable name.
std::string portable_warnings(std::string text, const KeyScan& scan, const std::vector<std::string>& search) {
    std::vector<std::pair<std::string, std::string>> names;
    for (const auto& file : scan.texts) names.emplace_back(file.first, portable_name(file.first, search));
    std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (const auto& [path, shown] : names)
        for (std::size_t at = text.find(path); at != std::string::npos; at = text.find(path, at + shown.size())) text.replace(at, path.size(), shown);
    return text;
}

// The fields after the magic of a compiled entry; false on a short or damaged file.
bool cache_read_body(const std::vector<std::uint8_t>& bytes, std::size_t p, std::uint32_t code, std::uint32_t nb, std::uint32_t ni, CompileResult& r) {
    CompileResult tmp;
    auto u32 = [&](std::uint32_t& v) { if (!core::in_bounds(bytes.size(), p, std::size_t{4})) return false; std::memcpy(&v, bytes.data() + p, 4); p += 4; return true; };
    if (!core::in_bounds(bytes.size(), p, std::size_t{code})) return false;
    tmp.code.assign(bytes.begin() + static_cast<std::ptrdiff_t>(p), bytes.begin() + static_cast<std::ptrdiff_t>(p + code));
    p += code;
    auto str = [&](std::string& s) { std::uint32_t n; if (!u32(n) || !core::in_bounds(bytes.size(), p, std::size_t{n})) return false; s.assign(reinterpret_cast<const char*>(bytes.data() + p), n); p += n; return true; };
    for (std::uint32_t i = 0; i < nb; ++i) {
        Binding b; std::uint32_t kind;
        std::uint32_t writable, texture;
        if (!str(b.name) || !u32(kind) || !u32(b.set) || !u32(b.slot) || !u32(b.count) || !u32(b.size) || !u32(writable) || !u32(texture)) return false;
        b.kind = static_cast<BindingKind>(kind);
        b.writable = writable != 0;
        if ((texture & 0xFFu) > static_cast<std::uint32_t>(core::TextureShape::Texture2DMSArray) || (texture >> 8) > static_cast<std::uint32_t>(core::TextureValue::Uint)) return false;
        b.texture = {static_cast<core::TextureShape>(texture & 0xFFu), static_cast<core::TextureValue>(texture >> 8)};
        tmp.bindings.push_back(std::move(b));
    }
    for (std::uint32_t i = 0; i < ni; ++i) {
        VertexInput in;
        if (!str(in.semantic) || !u32(in.location) || !u32(in.components)) return false;
        tmp.inputs.push_back(std::move(in));
    }
    tmp.threadgroup.resize(3);
    for (auto& v : tmp.threadgroup) if (!u32(v)) return false;
    if (!u32(tmp.shared_memory_bytes) || !u32(tmp.compute_storage_buffers) || !u32(tmp.compute_storage_images)) return false;
    std::uint32_t nu;
    if (!u32(nu)) return false;
    for (std::uint32_t i = 0; i < nu; ++i) {
        NonUniformAccess a;
        std::uint32_t marked;
        if (!str(a.resource) || !u32(marked) || !str(a.location)) return false;
        a.marked = marked != 0;
        tmp.non_uniform.push_back(std::move(a));
    }
    if (p != bytes.size()) {
        for (Binding& b : tmp.bindings) if (!u32(b.sampler_slot)) return false;
        std::uint32_t no;
        if (!u32(no)) return false;
        for (std::uint32_t i = 0; i < no; ++i) {
            StageOutput o;
            if (!str(o.name) || !u32(o.location) || !u32(o.components)) return false;
            tmp.outputs.push_back(std::move(o));
        }
    }
    if (p != bytes.size()) return false;
    r.code = std::move(tmp.code);
    r.bindings = std::move(tmp.bindings);
    r.inputs = std::move(tmp.inputs);
    r.outputs = std::move(tmp.outputs);
    r.threadgroup = std::move(tmp.threadgroup);
    r.shared_memory_bytes = tmp.shared_memory_bytes;
    r.compute_storage_buffers = tmp.compute_storage_buffers;
    r.compute_storage_images = tmp.compute_storage_images;
    r.non_uniform = std::move(tmp.non_uniform);
    return true;
}

// A port's limits of a profile from its platform data (shader_limits); the error names a malformed one.
std::string apply_platform_limits(std::string_view profile, ProfileRules& rules) {
    const core::json::Value* limits = platform::platform_data_member("shader_limits", profile);
    if (limits == nullptr) return {};
    const std::string where = "the platform data's shader_limits." + std::string(profile);
    if (limits->type() != core::json::Type::Object) return where + " is not an object";
    for (const auto& member : limits->as_object())
        if (member.first != "max_constant_buffers" && member.first != "storage_textures" && member.first != "metal_barycentrics") return where + "." + member.first + " is no shader limit";
    if (const core::json::Value* n = limits->find("max_constant_buffers"); n != nullptr) {
        if (n->type() != core::json::Type::Int || n->as_int() < 1 || n->as_int() > std::int64_t{0xFFFFFFFF}) return where + ".max_constant_buffers is not a whole number from 1 to 4294967295";
        rules.max_constant_buffers = static_cast<std::uint32_t>(n->as_int());
    }
    if (const core::json::Value* st = limits->find("storage_textures"); st != nullptr) {
        if (st->type() != core::json::Type::Bool) return where + ".storage_textures is not true or false";
        rules.storage_textures = st->as_bool();
    }
    if (const core::json::Value* mb = limits->find("metal_barycentrics"); mb != nullptr) {
        if (mb->type() != core::json::Type::Bool) return where + ".metal_barycentrics is not true or false";
        rules.metal_barycentrics = mb->as_bool();
    }
    return {};
}

enum class Entry : std::uint8_t { None, Compiled, Failed };

bool is_lower_hex16(std::string_view s) noexcept {
    if (s.size() != 16) return false;
    for (const char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool is_cache_blob_name(std::string_view name) noexcept {
    return name.size() == 20 && name.ends_with(".bin") && is_lower_hex16(name.substr(0, 16));
}

bool is_unchecked_name(std::string_view name) noexcept {
    return name.size() == 16 + kUncheckedEnding.size() && name.ends_with(kUncheckedEnding) && is_lower_hex16(name.substr(0, 16));
}

bool is_stale_cache_temp_name(std::string_view name) noexcept {
    const std::size_t at = name.find(".tmp-");
    return at != std::string_view::npos && (is_cache_blob_name(name.substr(0, at)) || is_unchecked_name(name.substr(0, at)));
}

// The unchecked file beside a cache entry's (manual 07, "The unchecked file").
std::string unchecked_of(std::string_view cache_file) { return std::string(cache_file.substr(0, cache_file.size() - std::string_view(".bin").size())).append(kUncheckedEnding); }

std::int64_t wall_clock_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string default_user_cache_dir() {
    std::string env;
    if (platform::get_env("JAGE_SHADER_CACHE", env) && !env.empty()) return env;
    return platform::join(platform::engine_cache_directory(), "shaders");
}

bool is_user_cache_dir(const std::string& dir) {
    bool explicit_dir = false;
    {
        std::lock_guard lock(g_mutex);
        explicit_dir = g_cache_dir_explicit;
    }
    if (!explicit_dir) return true;
    return platform::normalize(dir) == platform::normalize(default_user_cache_dir());
}

std::string resolve_cache_dir(std::string_view dir) {
    return dir.empty() ? cache_directory() : std::string(dir);
}

void reset_trim_tracking() noexcept {
    std::lock_guard lock(g_trim_state_mutex);
    g_trim_known = false;
    g_trim_estimated_bytes = 0;
    g_trim_writes = 0;
}

void touch_cache_blob_once(const std::string& file, std::uint64_t key) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, platform::parent_path(file), platform::EngineFolderOnly{});
    {
        std::lock_guard lock(g_touched_mutex);
        if (!g_touched_keys.insert(key).second) return;
    }
    (void)platform::touch_modified_time(file);
}

bool trim_cache_locked_impl(std::uint64_t trigger_bytes, std::uint64_t target_bytes, const std::string& dir, std::string_view keep_file, bool blocking, std::uint32_t lock_wait_ms, CacheStats& out) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    out = CacheStats{};
    out.directory = dir;
    out.max_bytes = trigger_bytes;
    if (dir.empty() || !platform::is_directory(dir)) return true;

    std::unique_lock<std::mutex> exec_lock(g_trim_exec_mutex, std::defer_lock);
    if (blocking) exec_lock.lock();
    else if (!exec_lock.try_lock()) return false;

    const std::string lock_path = platform::join(dir, ".trim.lock");
    platform::FileLock flock;
    bool busy = false;
    if (blocking) {
        const std::uint32_t attempts = std::max<std::uint32_t>(1u, (lock_wait_ms + 9u) / 10u);
        for (std::uint32_t attempt = 0; attempt < attempts; ++attempt) {
            if (flock.acquire(lock_path, &busy)) break;
            if (!busy) {
                out.ok = false;
                out.error = "cannot lock " + lock_path;
                return false;
            }
            if (attempt + 1 < attempts) platform::sleep_ns(10'000'000);
        }
        if (!flock.held()) {
            out.ok = false;
            out.error = "another process holds .trim.lock";
            return false;
        }
    } else if (!flock.acquire(lock_path, &busy)) {
        return false;
    }

    g_trim_scans.fetch_add(1, std::memory_order_relaxed);
    std::vector<platform::FileInfo> listing;
    if (!platform::list_directory(dir, listing)) {
        out.ok = false;
        out.error = "cannot list " + dir;
        return false;
    }

    struct Blob {
        std::string name;
        std::uint64_t size = 0;
        std::int64_t modified_ns = 0;
    };
    const std::int64_t now_ns = wall_clock_ns();
    std::vector<Blob> blobs;
    std::uint64_t total_bytes = 0;
    for (const platform::FileInfo& f : listing) {
        if (f.directory || f.link) continue;
        if (is_stale_cache_temp_name(f.name)) {
            if (now_ns - f.modified_ns > kStaleCacheTempNs) (void)platform::remove_file(platform::join(dir, f.name));
            continue;
        }
        if (!is_cache_blob_name(f.name) && !is_unchecked_name(f.name)) continue;
        blobs.push_back(Blob{f.name, f.size, f.modified_ns});
        total_bytes += f.size;
    }

    std::uint64_t remaining_entries = static_cast<std::uint64_t>(blobs.size());
    if (total_bytes > trigger_bytes) {
        std::sort(blobs.begin(), blobs.end(), [](const Blob& a, const Blob& b) {
            return a.modified_ns != b.modified_ns ? a.modified_ns < b.modified_ns : a.name < b.name;
        });
        for (const Blob& b : blobs) {
            if (total_bytes <= target_bytes) break;
            if (!keep_file.empty() && b.name == keep_file) continue;
            const std::string path = platform::join(dir, b.name);
            if (platform::remove_file(path) || !platform::exists(path)) {
                total_bytes -= b.size;
                --remaining_entries;
                ++out.removed_entries;
                out.removed_bytes += b.size;
            }
        }
    }

    out.entries = remaining_entries;
    out.bytes = total_bytes;
    {
        std::lock_guard lock(g_trim_state_mutex);
        if (g_trim_dir == dir) {
            g_trim_known = true;
            g_trim_estimated_bytes = total_bytes;
            g_trim_writes = 0;
        }
    }
    return true;
}

void maybe_trim_cache(const std::string& dir, std::string_view keep_file, std::uint64_t written_bytes) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    const std::uint64_t limit = cache_max_bytes();
    if (limit == 0 || dir.empty()) return;
    if (!cache_max_bytes_explicit() && !is_user_cache_dir(dir)) return;
    bool should_trim = false;
    {
        std::lock_guard lock(g_trim_state_mutex);
        if (g_trim_dir != dir) {
            g_trim_dir = dir;
            g_trim_known = false;
            g_trim_estimated_bytes = 0;
            g_trim_writes = 0;
        }
        g_trim_estimated_bytes += written_bytes;
        ++g_trim_writes;
        should_trim = !g_trim_known || g_trim_estimated_bytes > limit || g_trim_writes >= kTrimRescanInterval;
    }
    if (!should_trim) return;
    const std::uint64_t low_water = limit - (limit >> 3);
    CacheStats ignored;
    (void)trim_cache_locked_impl(limit, low_water, dir, keep_file, false, 0, ignored);
}

// The files DXIL comes from, as one hash over the library that is loaded; empty when nobody knows which one that is.
std::string dxc_identity() {
#if defined(_WIN32)
    const std::string dir = platform::executable_directory();
    constexpr const char* kFiles[] = {"dxcompiler.dll", "dxil.dll"};
#elif defined(__APPLE__)
    const std::string dir = dxc_directory();
    constexpr const char* kFiles[] = {"libdxcompiler.dylib"};
#else
    const std::string dir = dxc_directory();
    constexpr const char* kFiles[] = {"libdxcompiler.so"};
#endif
    if (dir.empty()) return {};
    std::string stamp;
    for (const char* file : kFiles) {
        platform::FileInfo info;
        const std::string path = platform::join(dir, file);
        if (!platform::stat(path, info)) return {};
        stamp += path + " " + std::to_string(info.size) + " " + std::to_string(info.modified_ns) + "\n";
    }
    static std::mutex mutex;
    static std::string known, identity;
    const std::lock_guard lock(mutex);
    if (stamp == known) return identity;
    std::string hashes;
    for (const char* file : kFiles) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(dir, file), bytes)) return {};
        hashes += std::string(file) + " " + core::sha256(bytes).hex() + "\n";
    }
    known = std::move(stamp);
    identity = std::move(hashes);
    return identity;
}

// The DXC library that made a cached dxil entry, behind the entry's own bytes; the pack and every other target carry none.
void add_dxc(std::vector<std::uint8_t>& bytes, const std::string& dxc) {
    if (dxc.empty()) return;
    const std::uint32_t tail[] = {static_cast<std::uint32_t>(dxc.size()), kDxcMagic};
    const auto* at = reinterpret_cast<const std::uint8_t*>(tail);
    bytes.insert(bytes.end(), dxc.begin(), dxc.end());
    bytes.insert(bytes.end(), at, at + sizeof tail);
}
std::string take_dxc(std::vector<std::uint8_t>& bytes) {
    std::uint32_t tail[2] = {};
    if (bytes.size() < sizeof tail) return {};
    const std::size_t end = bytes.size() - sizeof tail;
    std::memcpy(tail, bytes.data() + end, sizeof tail);
    if (tail[1] != kDxcMagic || tail[0] > end) return {};
    const std::string dxc(reinterpret_cast<const char*>(bytes.data() + end - tail[0]), tail[0]);
    bytes.resize(end - tail[0]);
    return dxc;
}

// A stored result: a compiled blob, or a request whose compile failed when its game was built.
Entry parse_entry(const std::vector<std::uint8_t>& bytes, CompileResult& r) {
    if (bytes.size() < 8) return Entry::None;
    std::size_t p = 0;
    auto u32 = [&](std::uint32_t& v) { if (!core::in_bounds(bytes.size(), p, std::size_t{4})) return false; std::memcpy(&v, bytes.data() + p, 4); p += 4; return true; };
    std::uint32_t magic = 0, code = 0, nb = 0, ni = 0, nw = 0;
    if (!u32(magic)) return Entry::None;
    if (magic == kFailedMagic) {
        std::uint32_t n = 0;
        if (!u32(n) || n != bytes.size() - p) return Entry::None;
        r.diagnostics.assign(reinterpret_cast<const char*>(bytes.data() + p), n);
        return Entry::Failed;
    }
    // layout: u32 magic, code size, binding count, input count, warnings size; warnings, code, bindings, inputs; threadgroup x3; non-uniform
    if (magic != kCacheMagic || !u32(code) || !u32(nb) || !u32(ni) || !u32(nw) || !core::in_bounds(bytes.size(), p, std::size_t{nw})) return Entry::None;
    std::string warnings(reinterpret_cast<const char*>(bytes.data() + p), nw);
    if (!cache_read_body(bytes, p + nw, code, nb, ni, r)) return Entry::None;
    r.diagnostics = warnings;
    r.compiler_warnings = std::move(warnings);
    return Entry::Compiled;
}

// The entry at `file`. With `loaded_dxc` an entry of another DXC library is none.
Entry cache_read(const std::string& file, CompileResult& r, bool touch_on_hit = false, bool loaded_dxc = false) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, platform::parent_path(file), platform::EngineFolderOnly{});
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return Entry::None;
    if (const std::string made_by = take_dxc(bytes); loaded_dxc && !made_by.empty()) {
        const std::string loaded = dxc_identity();
        if (!loaded.empty() && loaded != made_by) return Entry::None;
    }
    const Entry entry = parse_entry(bytes, r);
    if (entry == Entry::Compiled && touch_on_hit) (void)platform::touch_modified_time(file);
    return entry;
}

// Puts an entry into the user's cache. Another process may write the same one meanwhile: its key names its bytes.
void put_entry(const std::string& file, std::span<const std::uint8_t> bytes) {
    const std::string dir(platform::parent_path(file));
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    (void)platform::create_directories(dir);
    std::string full;
    if (platform::write_file(file, bytes, full)) {
        if (const std::string unchecked = unchecked_of(file); platform::exists(unchecked)) (void)platform::remove_file(unchecked);
        return maybe_trim_cache(dir, platform::file_name(file), bytes.size());
    }
    if (platform::FileInfo info; platform::stat(file, info) && !info.directory && info.size == bytes.size()) return;
    bool first = false;
    {
        const std::lock_guard lock(g_unwritten_mutex);
        first = g_unwritten.empty();
        g_unwritten.insert(file);
    }
    if (first)
        core::emit(full.empty() ? core::Severity::Warning : core::Severity::Error, "shaders", "the shader cache " + dir + " cannot be written" + full + ", so the next start compiles again what this one compiles: free space on its disk or name another folder with JAGE_SHADER_CACHE");
}

// Over the key's name and the entry: a cut or damaged unchecked file, or another key's, is none.
core::Sha256 unchecked_seal(std::string_view file, std::span<const std::uint8_t> entry) {
    const std::string_view key = platform::file_name(file).substr(0, 16);
    std::vector<std::uint8_t> sealed(key.begin(), key.end());
    sealed.insert(sealed.end(), entry.begin(), entry.end());
    return core::sha256(sealed);
}

void unchecked_write(const std::string& file, std::vector<std::uint8_t> entry, const std::string& dxc) {
    add_dxc(entry, dxc);
    const core::Sha256 seal = unchecked_seal(file, entry);
    std::vector<std::uint8_t> bytes(sizeof kUncheckedMagic);
    std::memcpy(bytes.data(), &kUncheckedMagic, sizeof kUncheckedMagic);
    bytes.insert(bytes.end(), seal.bytes.begin(), seal.bytes.end());
    bytes.insert(bytes.end(), entry.begin(), entry.end());
    const std::string dir(platform::parent_path(file));
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    (void)platform::create_directories(dir);
    if (platform::write_file(file, bytes)) maybe_trim_cache(dir, platform::file_name(file), bytes.size());  // a folder that takes no file is told of by the entry
}

bool unchecked_read(const std::string& file, CompileResult& r) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, platform::parent_path(file), platform::EngineFolderOnly{});
    std::vector<std::uint8_t> bytes;
    if (!platform::exists(file) || !platform::read_file(file, bytes)) return false;
    core::Sha256 seal;
    const std::size_t head = sizeof kUncheckedMagic + seal.bytes.size();
    if (bytes.size() < head || std::memcmp(bytes.data(), &kUncheckedMagic, sizeof kUncheckedMagic) != 0) return false;
    std::memcpy(seal.bytes.data(), bytes.data() + sizeof kUncheckedMagic, seal.bytes.size());
    bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(head));
    if (unchecked_seal(file, bytes) != seal) return false;
    if (const std::string made_by = take_dxc(bytes); !made_by.empty()) {
        const std::string loaded = dxc_identity();
        if (!loaded.empty() && loaded != made_by) return false;
    }
    return parse_entry(bytes, r) == Entry::Compiled;
}

// `bytes` as compiled_entry writes them, `dxc` the library that made a dxil one.
void cache_write(const std::string& file, std::vector<std::uint8_t> bytes, const std::string& dxc) {
    add_dxc(bytes, dxc);
    put_entry(file, bytes);
}

// What answers a key without a compile: a built game's pack, the cache, the engine's own set, whose entry the cache then holds as well.
Entry stored_entry(const std::string& precompiled, const std::string& cache_dir, const std::string& name, CompileResult& r) {
    Entry entry = precompiled.empty() ? Entry::None : cache_read(platform::join(precompiled, name), r);
    if (entry != Entry::None || (!precompiled.empty() && !backend::present())) return entry;
    const std::string cached = platform::join(cache_dir, name);
    entry = cache_read(cached, r, true, backend::present());
    if (entry != Entry::None || !backend::present()) return entry;
    const std::string shipped = platform::join(shipped_directory(), name);
    if (cache_read(shipped, r, false, true) != Entry::Compiled) return Entry::None;
    g_shipped_hits.fetch_add(1, std::memory_order_relaxed);
    if (std::vector<std::uint8_t> bytes; platform::read_file(shipped, bytes)) put_entry(cached, bytes);
    return Entry::Compiled;
}

// Takes the shared store's answer for a key into the local cache, byte for byte; `refused` when it is damaged or another key's.
Entry shared_read(SharedStore& store, const core::Sha256& key, const std::atomic<bool>* stop, const std::string& cache_file, const std::string& dxc, CompileResult& r, bool& refused) {
    JAGE_PROFILE_ZONE("shared-shader-read", "shaders");
    std::vector<std::uint8_t> bytes, entry;
    if (!store.fetch(key, stop, bytes)) {
        if (store.answers()) core::counter("shared-shader-misses", "shaders", static_cast<std::int64_t>(g_shared_misses.fetch_add(1, std::memory_order_relaxed) + 1));
        return Entry::None;
    }
    if (read_shared_entry(key, bytes, entry) && parse_entry(entry, r) == Entry::Compiled) {
        core::counter("shared-shader-hits", "shaders", static_cast<std::int64_t>(g_shared_hits.fetch_add(1, std::memory_order_relaxed) + 1));
        cache_write(cache_file, entry, dxc);
        return Entry::Compiled;
    }
    refused = true;
    if (g_shared_refused.fetch_add(1, std::memory_order_relaxed) == 0)
        core::emit(core::Severity::Warning, "shaders", "the cache server's compiled shader " + key.hex() + " is damaged and is not used; this machine compiles it, and the server answers again once that entry is deleted there (manual 07)");
    return Entry::None;
}

std::string describe(const NonUniformAccess& a, const CompileRequest& req) {
    std::string s = "non-uniform resource index (" + a.resource + ") in " + std::string(platform::file_name(req.source_path)) + " " + req.entry;
    if (!a.location.empty()) s += " at " + a.location;
    s += a.marked ? " (marked NonUniformResourceIndex)" : "";
    s += ": the index is not dynamically uniform per draw; an error in the low profile, use a per-draw index, a texture array or an atlas";
    return s;
}

// The profile's rule over the result's accesses: errors fail the compile, warnings are reported or captured.
void apply_uniformity(const CompileRequest& req, const ProfileRules& rules, CompileResult& r, bool silent, std::vector<std::string>* deferred_warnings) {
    if (r.non_uniform.empty()) return;
    std::string text;
    for (const NonUniformAccess& a : r.non_uniform) text += (rules.non_uniform_index == RuleSeverity::Error ? "error: " : "warning: ") + describe(a, req) + "\n";
    r.diagnostics += text;
    if (rules.non_uniform_index == RuleSeverity::Error) r.ok = false;
    else if (deferred_warnings != nullptr) deferred_warnings->push_back(text);
    else if (!silent) core::emit(core::Severity::Warning, "shaders", text);
}

// The profile's rules over a result, its accesses last.
void apply_rule(const CompileRequest& req, const ProfileRules& rules, CompileResult& r, bool silent = false, std::vector<std::string>* deferred_warnings = nullptr) {
    // a profile without storage textures: checked here, after a compile and after a cache hit alike, since the rule is not in the key
    if (!rules.storage_textures) {
        std::string names;
        for (const Binding& b : r.bindings) if (b.kind == BindingKind::StorageTexture) names += (names.empty() ? "" : ", ") + b.name;
        if (!names.empty()) {
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " writes the storage textures " + names + ", which the shader profile '" + req.profile +
                             "' does not have (manual 07, \"Storage textures\"); write a storage buffer there or leave the pass out of the profile\n";
            r.ok = false;
            return;
        }
    }
    if (!target_info(req.target).limitation.empty()) {
        const std::string message(target_info(req.target).limitation);
        r.diagnostics += "warning: " + message + "\n";
        if (deferred_warnings != nullptr) deferred_warnings->push_back(message);
        else if (!silent) core::emit(core::Severity::Warning, "shaders", message);
    }
    apply_uniformity(req, rules, r, silent, deferred_warnings);
}

// Per-key in-flight compile deduplication; g_inflight_mutex never nests with g_mutex.
struct InFlightKey {
    std::uint64_t key = 0;
    std::uint32_t max_constant_buffers = 0;
    std::uint32_t max_constant_buffer_bytes = 0;
    bool storage_textures = true;
    bool operator<(const InFlightKey& o) const noexcept {
        return std::tie(key, max_constant_buffers, max_constant_buffer_bytes, storage_textures) <
               std::tie(o.key, o.max_constant_buffers, o.max_constant_buffer_bytes, o.storage_textures);
    }
};
struct LaterCheck;
struct InFlight {
    bool done = false;
    CompileResult raw;
    std::shared_ptr<LaterCheck> later;  // set with `done`: the result was handed out before its uniformity check, and the entry stays until that is made
};
// never destroyed: a thread may still wait for another's compile when a game ends the process
std::mutex& g_inflight_mutex = *new std::mutex;
std::condition_variable& g_inflight_cv = *new std::condition_variable;
std::map<InFlightKey, std::shared_ptr<InFlight>>& g_inflight = *new std::map<InFlightKey, std::shared_ptr<InFlight>>;
std::deque<std::shared_ptr<LaterCheck>>& g_later_checks = *new std::deque<std::shared_ptr<LaterCheck>>;  // under g_inflight_mutex: those that wait
std::vector<std::string>& g_checked_sources = *new std::vector<std::string>;                             // under g_inflight_mutex: the sources run_later_checks is at
std::set<std::string>& g_told_failures = *new std::set<std::string>;                                     // under g_inflight_mutex: what failed checks said since none waited
constinit thread_local unsigned t_checks_follow = 0;  // ChecksFollow scopes of the thread
constinit thread_local unsigned t_unchecked_answers = 0;  // its UncheckedAnswers scopes

}  // namespace

std::string_view stage_name(Stage s) noexcept { return kStageNames[static_cast<int>(s)]; }
std::string_view entry_function_name(std::string_view entry JAGE_LIFETIMEBOUND) noexcept { return entry.substr(0, entry.find('<')); }

bool vulkan_table_binding(std::string_view name, std::uint32_t& binding) noexcept {
    static constexpr std::pair<std::string_view, VulkanTable> kTables[] = {{"gTextures", VulkanTable::Textures}, {"gTexturesCube", VulkanTable::TexturesCube}, {"gTexturesArray", VulkanTable::TexturesArray},
                                                                           {"gTextures3D", VulkanTable::Textures3D}, {"gSamplers", VulkanTable::Samplers}, {"gBuffers", VulkanTable::Buffers},
                                                                           {"gTexturesMS", VulkanTable::TexturesMS}};
    for (const auto& [table, at] : kTables)
        if (name == table) { binding = static_cast<std::uint32_t>(at); return true; }
    return false;
}

std::vector<std::pair<std::string, Stage>> declared_entries(std::string_view text) {
    std::vector<std::string_view> lines;
    for (std::size_t b = 0; b <= text.size();) {
        const std::size_t e = text.find('\n', b);
        lines.push_back(text.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b));
        if (e == std::string_view::npos) break;
        b = e + 1;
    }
    auto strip_attributes = [](std::string_view s) {
        for (;;) {
            const std::size_t first = s.find_first_not_of(" \t");
            if (first == std::string_view::npos || s.substr(first).starts_with("//")) return std::string_view();
            if (s[first] != '[') return s.substr(first);
            const std::size_t close = s.find(")]", first);
            if (close == std::string_view::npos) return std::string_view();
            s = s.substr(close + 2);
        }
    };
    std::vector<std::pair<std::string, Stage>> out;
    int capture_depth = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::size_t first = lines[i].find_first_not_of(" \t");
        if (first == std::string_view::npos) continue;
        if (capture_depth == 0) {
            if (lines[i].compare(first, 28, "#ifdef JAGE_IMPOSTOR_CAPTURE") == 0) { capture_depth = 1; continue; }
        } else {
            if (lines[i].compare(first, 3, "#if") == 0) ++capture_depth;
            else if (lines[i].compare(first, 6, "#endif") == 0) --capture_depth;
            continue;
        }
        if (lines[i].compare(first, 9, "[shader(\"") != 0) continue;
        const std::size_t q = lines[i].find('"', first + 9);
        if (q == std::string_view::npos) continue;
        const std::string_view stage = lines[i].substr(first + 9, q - first - 9);
        std::string_view decl = strip_attributes(lines[i]);
        for (std::size_t j = i + 1; decl.empty() && j < lines.size(); ++j) decl = strip_attributes(lines[j]);
        const std::size_t paren = decl.find('(');
        if (paren == std::string_view::npos) continue;
        std::size_t name_end = paren;
        while (name_end > 0 && decl[name_end - 1] == ' ') --name_end;
        // a generic entry (lit.slang's fsLit<let V : uint>) with every bit of its value parameter set
        std::string generic_args;
        if (name_end > 0 && decl[name_end - 1] == '>') {
            const std::size_t open = decl.rfind('<', name_end - 1);
            if (open == std::string_view::npos) continue;
            generic_args = "<2147483647>";
            name_end = open;
        }
        std::size_t name_begin = name_end;
        while (name_begin > 0 && (std::isalnum(static_cast<unsigned char>(decl[name_begin - 1])) || decl[name_begin - 1] == '_')) --name_begin;
        Stage s = Stage::Vertex;
        bool known = false;
        for (int k = 0; k < 5; ++k) if (stage == kStageNames[k]) { s = static_cast<Stage>(k); known = true; }
        if (!known) continue;
        out.emplace_back(std::string(decl.substr(name_begin, name_end - name_begin)) + generic_args, s);
    }
    return out;
}

std::vector<CompileRequest> library_requests(Target target, std::string_view profile) {
    const std::string lib = engine_library_path();
    std::vector<std::string> subs{"."};
    for (std::size_t i = 0; i < subs.size(); ++i) {
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(platform::join(lib, subs[i]), entries)) continue;
        std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& e : entries) if (e.directory) subs.push_back(subs[i] == "." ? e.name : subs[i] + "/" + e.name);
    }
    std::vector<CompileRequest> out;
    for (const std::string& sub : subs) {
        std::vector<platform::FileInfo> files;
        if (!platform::list_directory(platform::join(lib, sub), files)) continue;
        std::sort(files.begin(), files.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& info : files) {
            if (info.directory || platform::extension(info.name) != ".slang") continue;
            if (!library_source_for_target(target, sub == "." ? info.name : sub + "/" + info.name)) continue;
            const std::string path = platform::join(platform::join(lib, sub), info.name);
            std::string text;
            if (!platform::read_text(path, text)) continue;
            for (const auto& [entry, stage] : declared_entries(text)) {
                CompileRequest req;
                req.source_path = path;
                req.search_paths = library_search_paths(path);
                req.entry = entry;
                req.stage = stage;
                req.target = target;
                req.profile = std::string(profile);
                req.site = "library";
                // its kernels are empty without the define, as the low forms, which draw no relief, leave them
                if (info.name == "terrain_relief_compose.slang" && !profile_rules(profile).low_variant) req.defines.emplace_back("JAGE_TERRAIN_RELIEF=1");
                out.push_back(std::move(req));
            }
        }
    }
    return out;
}

ProfileRules profile_rules(std::string_view profile) noexcept {
    ProfileRules r;
    r.metal_barycentrics = metal_barycentrics();
    if (profile == "low") {
        r.bindless_table = BindlessTable::ConstantBuffer;
        r.non_uniform_index = RuleSeverity::Error;
        r.low_variant = true;
        r.shadow_penumbra = false;
    } else if (profile == kSlotsProfile) {
        r.bindless_table = BindlessTable::Slots;
        r.non_uniform_index = RuleSeverity::Error;
        r.low_variant = true;
        r.shadow_penumbra = false;
        r.max_constant_buffer_bytes = kSlotConstantBufferBytes;
    } else if (profile == kMetalNoBarycentricsProfile) {
        r.metal_barycentrics = false;
    }
    return r;
}

std::string constant_buffer_bytes_excess(std::span<const Binding> bindings, std::uint32_t limit) {
    if (limit == 0) return {};
    std::string names;
    for (const Binding& b : bindings)
        if ((b.kind == BindingKind::ConstantBuffer || b.kind == BindingKind::PushConstant) && b.size > limit) names += (names.empty() ? "" : ", ") + b.name + " (" + std::to_string(b.size) + " bytes)";
    if (names.empty()) return {};
    return "declares the constant buffers " + names + ", the profile allows " + std::to_string(limit) + " bytes a constant buffer (manual 07, \"Texture slots\"); read the data through a record buffer";
}

bool slot_split(std::string_view source, SlotSplit& out, std::string& error, bool wgsl) {
    static constexpr std::pair<std::string_view, std::uint32_t SlotSplit::*> kTypes[] = {
        {"JAGE_SLOTS_2D", &SlotSplit::tex2d}, {"JAGE_SLOTS_CUBE", &SlotSplit::cube}, {"JAGE_SLOTS_ARRAY", &SlotSplit::array}, {"JAGE_SLOTS_3D", &SlotSplit::volume}};
    out = SlotSplit{};
    for (int pass = 0; pass < (wgsl ? 2 : 1); ++pass)
    for (const auto& [base, field] : kTypes) {
        // the WGSL lines are the base names with _WGSL, read after the others
        const std::string name = std::string(base) + (pass == 1 ? "_WGSL" : "");
        const std::string directive = "#define " + name + " ";
        const std::size_t at = source.find(directive);
        if (at == std::string_view::npos) continue;
        std::size_t p = at + directive.size();
        std::uint32_t n = 0;
        std::size_t digits = 0;
        while (p < source.size() && source[p] >= '0' && source[p] <= '9' && digits < 3) { n = n * 10u + static_cast<std::uint32_t>(source[p] - '0'); ++p; ++digits; }
        if (digits == 0 || (p < source.size() && source[p] != '\n' && source[p] != '\r' && source[p] != ' ')) { error = name + " is not a whole number"; return false; }
        out.*field = n;
    }
    const std::uint32_t sum = out.tex2d + out.cube + out.array + out.volume;
    if (sum > kSlotUnits) {
        error = "declares " + std::to_string(sum) + " texture slots (2D " + std::to_string(out.tex2d) + ", cube " + std::to_string(out.cube) + ", array " + std::to_string(out.array) + ", 3D " + std::to_string(out.volume) +
                "), the slots profile has " + std::to_string(kSlotUnits) + " beside the " + std::to_string(kRecordUnits) + " record textures (manual 07, \"Texture slots\")";
        return false;
    }
    return true;
}

std::string constant_buffer_excess(std::span<const Binding> bindings, std::uint32_t limit) {
    if (limit == 0) return {};
    std::uint32_t count = 0;
    std::string names;
    for (const Binding& b : bindings) {
        if (b.kind != BindingKind::ConstantBuffer && b.kind != BindingKind::PushConstant) continue;
        ++count;
        names += (names.empty() ? "" : ", ") + b.name;
    }
    if (count <= limit) return {};
    return "declares " + std::to_string(count) + " constant buffers (" + names + "), the profile allows " + std::to_string(limit) + " per stage including the push block and the handle-table windows; turn constant buffers into storage buffers or merge them";
}

void shutdown() noexcept {
    for (bool ended = false; !ended;) {
        drop_later_checks();
        std::unique_lock lock(g_inflight_mutex);
        g_inflight_cv.wait(lock, [] { return g_inflight.empty() || !g_later_checks.empty(); });  // a compile under way may still leave its check
        ended = g_inflight.empty() && g_later_checks.empty();
    }
    backend::release();
}

BatchScope::BatchScope() noexcept { backend::enter_batch(); }
BatchScope::~BatchScope() noexcept { backend::leave_batch(); }

std::string_view slang_version() noexcept { return JAGE_SLANG_VERSION_TEXT; }  // the pinned release; the Slang backend asserts it is the one it links
std::string_view dxc_version() noexcept { return JAGE_DXC_VERSION_TEXT; }
bool compiler_available() noexcept { return backend::present(); }
void withhold_compiler(bool withheld) noexcept { backend::withhold(withheld); }

std::string dxc_directory() {
#if defined(_WIN32)
    return {};
#else
#if defined(__APPLE__)
    constexpr const char* kLibrary = "libdxcompiler.dylib";
#else
    constexpr const char* kLibrary = "libdxcompiler.so";
#endif
    std::string env;
    if (platform::get_env("JAGE_DXC_DIR", env)) return platform::exists(platform::join(env, kLibrary)) ? platform::normalize(env) : std::string();
    // from an install's or a build tree's program, jage-shaderc and the test programs
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../share/jage/dxc", "../../share/jage/dxc", "../../../share/jage/dxc"}) {
        const std::string dir = platform::normalize(platform::join(exe, rel));
        if (platform::exists(platform::join(dir, kLibrary))) return dir;
    }
    return {};
#endif
}

bool target_compiles([[maybe_unused]] Target target, std::string& why) {
    why.clear();
    if (!backend::present()) { why = "this program carries no shader compiler"; return false; }
#if !defined(_WIN32)
    // an installed engine's DXC is its part dxil, fetched when a Windows game first needs it
    std::string part;
    if (target_info(target).code == core::ShaderCode::Dxil && dxc_directory().empty() && !(core::fetch_engine_part("dxil", part) && !dxc_directory().empty())) {
        why = !part.empty() ? part : "DXIL needs Microsoft's DXC " + std::string(dxc_version()) + ", which this engine does not have (share/jage/dxc; in a source tree the target jage_dxc builds it)";
        return false;
    }
#endif
    return true;
}

void set_platform_library(std::string_view profile, std::string_view directory) {
    std::lock_guard lock(g_mutex);
    if (directory.empty()) g_platform_libraries.erase(std::string(profile));
    else g_platform_libraries[std::string(profile)] = std::string(directory);
}
std::string platform_library(std::string_view profile) { std::lock_guard lock(g_mutex); return platform_library_locked(profile); }

namespace {
std::mutex g_library_mutex;
std::string g_library_dir;
}  // namespace

void set_engine_library_path(std::string_view dir) {
    std::lock_guard lock(g_library_mutex);
    g_library_dir = dir.empty() ? std::string() : platform::normalize(dir);
}

std::string engine_library_path() {
    {
        std::lock_guard lock(g_library_mutex);
        if (!g_library_dir.empty()) return g_library_dir;
    }
    std::string env;
    if (platform::get_env("JAGE_SHADER_LIBRARY", env)) return env;
    // the checkout layout: <exe>/../../engine/shaders/library (build/<preset>/cli/jage) and the installed layout <exe>/../share/jage/shaders
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../../engine/shaders/library", "../../../engine/shaders/library", "../share/jage/shaders"}) {
        const std::string n = platform::normalize(platform::join(exe, rel));
        if (platform::is_directory(n)) return n;
    }
    return platform::normalize(platform::join(exe, "../share/jage/shaders"));
}

const std::string& editor_shader_directory() {
    static const std::string dir = [] {
        const std::string exe = platform::executable_directory();
        for (const char* up : {"..", "../..", "../../..", "../../../..", "../../../../..", "../share/jage"}) {
            const std::string candidate = platform::normalize(platform::join(platform::join(exe, up), "engine/editor/shaders"));
            if (platform::is_directory(candidate)) return candidate;
        }
        return std::string{};
    }();
    return dir;
}

namespace {
std::mutex g_dependency_mutex;
std::string g_dependency_library, g_dependency_dir;  // the last folder found for one library path: a lookup that finds none is made again
}  // namespace

std::string dependency_library_path() {
    std::string env;
    if (platform::get_env("JAGE_SHADER_DEPENDENCIES", env) && !env.empty()) return platform::normalize(env);
    const std::string library = engine_library_path();
    {
        std::lock_guard lock(g_dependency_mutex);
        if (!g_dependency_dir.empty() && g_dependency_library == library) return g_dependency_dir;
    }
    std::string found;
    // beside the library: share/jage of an installed engine, the folder of a player
    if (const std::string beside = platform::normalize(platform::join(library, "../shader-dependencies")); platform::is_directory(beside)) found = beside;
    // the build tree above build/<preset>/cli/jage and the test executables deeper down
    if (found.empty()) {
        const std::string exe = platform::executable_directory();
        for (const char* rel : {"../share/jage/shader-dependencies", "../../share/jage/shader-dependencies", "../../../share/jage/shader-dependencies", "../../../../share/jage/shader-dependencies"}) {
            const std::string n = platform::normalize(platform::join(exe, rel));
            if (platform::is_directory(n)) { found = n; break; }
        }
    }
    if (!found.empty()) {
        std::lock_guard lock(g_dependency_mutex);
        g_dependency_library = library;
        g_dependency_dir = found;
    }
    return found;
}

void set_default_profile(std::string_view profile) { std::lock_guard lock(g_mutex); g_default_profile = std::string(profile); }
std::string default_profile() { std::lock_guard lock(g_mutex); return g_default_profile; }
void set_metal_barycentrics(bool supported) noexcept { g_metal_barycentrics.store(supported, std::memory_order_relaxed); }
bool metal_barycentrics() noexcept { return g_metal_barycentrics.load(std::memory_order_relaxed); }
void set_metal_quad_guard(bool on) noexcept { g_metal_quad_guard.store(on, std::memory_order_relaxed); }
bool metal_quad_guard() noexcept { return g_metal_quad_guard.load(std::memory_order_relaxed); }

void set_cache_directory(std::string_view dir) {
    {
        std::lock_guard lock(g_mutex);
        g_cache_dir = std::string(dir);
        g_cache_dir_explicit = !g_cache_dir.empty();
    }
    {
        std::lock_guard lock(g_touched_mutex);
        g_touched_keys.clear();
    }
    reset_trim_tracking();
}
std::string cache_directory() {
    std::lock_guard lock(g_mutex);
    if (g_cache_dir.empty()) {
        g_cache_dir_explicit = false;
        g_cache_dir = default_user_cache_dir();
    }
    return g_cache_dir;
}

bool parse_cache_size(std::string_view text, std::uint64_t& out) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) text.remove_suffix(1);
    if (text.empty()) return false;
    std::uint64_t unit = 1;
    const char last = text.back();
    if (last == 'K' || last == 'k') unit = std::uint64_t{1} << 10;
    else if (last == 'M' || last == 'm') unit = std::uint64_t{1} << 20;
    else if (last == 'G' || last == 'g') unit = std::uint64_t{1} << 30;
    else if (last == 'T' || last == 't') unit = std::uint64_t{1} << 40;
    if (unit != 1) text.remove_suffix(1);
    if (text.empty() || text.size() > 20) return false;
    std::uint64_t n = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (n > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        n = n * 10 + digit;
    }
    if (n > std::numeric_limits<std::uint64_t>::max() / unit) return false;
    out = n * unit;
    return true;
}

void set_cache_max_bytes(std::uint64_t max_bytes) noexcept {
    {
        std::lock_guard lock(g_mutex);
        g_cache_max_set = true;
        g_cache_max_bytes = max_bytes;
    }
    reset_trim_tracking();
}

void reset_cache_max_bytes() noexcept {
    {
        std::lock_guard lock(g_mutex);
        g_cache_max_set = false;
        g_cache_max_bytes = kDefaultCacheMaxBytes;
    }
    reset_trim_tracking();
}

bool cache_max_bytes_explicit() noexcept {
    std::lock_guard lock(g_mutex);
    return g_cache_max_set;
}

std::uint64_t cache_max_bytes() {
    {
        std::lock_guard lock(g_mutex);
        if (g_cache_max_set) return g_cache_max_bytes;
    }
    std::string env;
    std::uint64_t parsed = 0;
    if (platform::get_env("JAGE_SHADER_CACHE_MAX_BYTES", env) && parse_cache_size(env, parsed)) return parsed;
    return kDefaultCacheMaxBytes;
}

std::uint64_t cache_trim_scans() noexcept {
    return g_trim_scans.load(std::memory_order_relaxed);
}

CacheStats cache_stats(std::string_view dir) {
    CacheStats s;
    s.directory = resolve_cache_dir(dir);
    s.max_bytes = cache_max_bytes();
    if (s.directory.empty() || !platform::is_directory(s.directory)) return s;
    std::vector<platform::FileInfo> listing;
    if (!platform::list_directory(s.directory, listing)) return s;
    for (const platform::FileInfo& f : listing) {
        if (f.directory || f.link || !(is_cache_blob_name(f.name) || is_unchecked_name(f.name))) continue;
        ++s.entries;
        s.bytes += f.size;
    }
    return s;
}

CacheStats trim_cache(std::uint64_t max_bytes, std::string_view dir, std::string_view keep_file, std::uint32_t lock_wait_ms) {
    CacheStats s;
    const std::string resolved = resolve_cache_dir(dir);
    if (!trim_cache_locked_impl(max_bytes, max_bytes, resolved, keep_file, true, lock_wait_ms, s)) {
        const std::string err = s.error.empty() ? "trim failed" : s.error;
        s = cache_stats(resolved);
        s.ok = false;
        s.error = err;
        s.max_bytes = max_bytes;
    }
    return s;
}

bool read_entry(std::uint64_t key, CompileResult& out, std::string_view profile) {
    const std::string file = key_hex(key) + ".bin";
    const std::string precompiled = precompiled_directory();
    const std::string cache = cache_directory();
    const Entry entry = stored_entry(precompiled, cache, file, out);
    if (entry != Entry::Compiled && (entry != Entry::None || !t_checks_follow || !backend::present())) return false;
    // the limits a compile checks on a hit, so a replayed entry over them never reaches a device
    const std::string running = profile.empty() ? default_profile() : std::string(profile);
    ProfileRules rules = profile_rules(running);
    std::string why = apply_platform_limits(running, rules);
    if (entry == Entry::None) {
        // Only a source request can schedule the check. Leave its file for that request.
        if (rules.non_uniform_index != RuleSeverity::Warning) return false;
        const std::string path = platform::join(cache, file);
        if (!unchecked_read(unchecked_of(path), out) && cache_read(path, out, true, true) != Entry::Compiled) return false;
    }
    out.ok = out.from_cache = true;
    out.key = key;
    if (why.empty()) why = constant_buffer_excess(out.bindings, rules.max_constant_buffers);
    if (why.empty()) why = constant_buffer_bytes_excess(out.bindings, rules.max_constant_buffer_bytes);
    if (why.empty() && !rules.storage_textures)
        for (const Binding& b : out.bindings)
            if (b.kind == BindingKind::StorageTexture) why = "writes the storage texture " + b.name + ", which the shader profile '" + running + "' does not have";
    if (why.empty()) return true;
    out.ok = false;
    out.diagnostics += "error: entry " + key_hex(key) + " " + why + "\n";
    return false;
}

void set_precompiled_directory(std::string_view dir) {
    { std::lock_guard lock(g_mutex); g_precompiled_dir = std::string(dir); }
    detail::reset_request_index();
}
std::string precompiled_directory() { std::lock_guard lock(g_mutex); return g_precompiled_dir; }
bool has_request_index() { return !backend::present() && detail::request_index(precompiled_directory()) != nullptr; }

void set_shipped_directory(std::string_view dir) { std::lock_guard lock(g_mutex); g_shipped_dir = std::string(dir); }
std::string shipped_directory() {
    std::lock_guard lock(g_mutex);
    if (g_shipped_dir.empty()) g_shipped_dir = platform::normalize(platform::join(platform::executable_directory(), "../share/jage/compiled-shaders"));
    return g_shipped_dir;
}
namespace {
constexpr std::string_view kMadePipelinesHead = "jage made pipelines 1\n";
constexpr std::uint64_t kMaxMadePipelinesBytes = 16ull << 20;
// The DXC library a file of `backend` belongs to; "-" on a backend that takes no DXIL and in a program without the library.
std::string made_pipelines_dxc(std::string_view backend) {
    const std::string dxc = backend == "d3d12" ? dxc_identity() : std::string();
    return dxc.empty() ? "-" : key_hex(core::xxh64(dxc.data(), dxc.size()));
}
}  // namespace
bool write_made_pipelines(std::string_view file, const MadePipelines& made) {
    std::string text(kMadePipelinesHead);
    text += made.backend + " " + std::string(core::build_commit()) + " " + made_pipelines_dxc(made.backend) + "\n";
    for (const std::uint64_t hash : made.hashes) text += key_hex(hash) + "\n";
    return platform::write_text(file, text);
}
bool read_made_pipelines(std::string_view file, MadePipelines& out, std::string* why) {
    const auto refuse = [&](std::string reason) {
        if (why != nullptr) *why = std::move(reason);
        return false;
    };
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(file, kMaxMadePipelinesBytes, bytes)) return refuse("it does not read");
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    constexpr std::string_view kNone = "it is no list of made pipelines";
    if (!text.starts_with(kMadePipelinesHead)) return refuse(std::string(kNone));
    text.remove_prefix(kMadePipelinesHead.size());
    const std::string_view owner = text.substr(0, text.find('\n'));
    const std::size_t engine_at = owner.find(' '), dxc_at = owner.rfind(' ');
    if (owner.size() == text.size() || engine_at == owner.npos || engine_at == 0 || engine_at == dxc_at) return refuse(std::string(kNone));
    text.remove_prefix(owner.size() + 1);
    const std::string_view backend = owner.substr(0, engine_at), engine = owner.substr(engine_at + 1, dxc_at - engine_at - 1), dxc = owner.substr(dxc_at + 1);
    if (!out.backend.empty() && backend != out.backend) return refuse("it is of the backend " + std::string(backend) + ", not of " + out.backend);
    if (engine != core::build_commit()) return refuse("it is of the engine " + std::string(engine) + ", not of " + std::string(core::build_commit()));
    if (const std::string own = made_pipelines_dxc(backend); own != "-" && dxc != "-" && dxc != own) return refuse("it is of another DXC library");
    if (text.size() % 17 != 0) return refuse(std::string(kNone));
    std::set<std::uint64_t> hashes;
    for (std::size_t at = 0; at < text.size(); at += 17) {
        std::uint64_t hash = 0;
        const char* begin = text.data() + at;
        const std::from_chars_result r = std::from_chars(begin, begin + 16, hash, 16);
        if (r.ec != std::errc() || r.ptr != begin + 16 || begin[16] != '\n') return refuse(std::string(kNone));
        hashes.insert(hash);
    }
    out.backend = std::string(backend);
    out.hashes.merge(hashes);
    return true;
}
std::uint64_t shipped_hits() noexcept { return g_shipped_hits.load(std::memory_order_relaxed); }
std::uint64_t cache_write_failures() noexcept {
    const std::lock_guard lock(g_unwritten_mutex);
    return g_unwritten.size();
}

void set_request_log(std::string_view file) {
    std::lock_guard lock(g_log_mutex);
    g_request_log = std::string(file);
    g_logged.clear();
    if (!g_request_log.empty()) (void)platform::write_text(g_request_log, "");
}

std::string_view pipeline_inputs() noexcept { return kPipelineInputs; }
void set_shared_store(SharedStore* store) noexcept { g_shared_store.store(store, std::memory_order_release); }
SharedStats shared_stats() noexcept {
    return {g_shared_hits.load(std::memory_order_relaxed), g_shared_misses.load(std::memory_order_relaxed), g_shared_refused.load(std::memory_order_relaxed), g_shared_stored.load(std::memory_order_relaxed)};
}
std::uint64_t cache_misses() noexcept { return g_cache_misses.load(std::memory_order_relaxed); }
std::uint64_t compiled_here() noexcept { return g_compiled_here.load(std::memory_order_relaxed); }

void set_miss_handler(MissHandler handler, void* user) {
    std::lock_guard lock(g_missing_mutex);
    g_miss_handler = handler;
    g_miss_user = user;
}

std::vector<std::uint8_t> compiled_entry(const CompileResult& r) {
    std::vector<std::uint8_t> bytes;
    auto u32 = [&](std::uint32_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); bytes.insert(bytes.end(), p, p + 4); };
    auto str = [&](const std::string& s) { u32(static_cast<std::uint32_t>(s.size())); bytes.insert(bytes.end(), s.begin(), s.end()); };
    u32(kCacheMagic); u32(static_cast<std::uint32_t>(r.code.size())); u32(static_cast<std::uint32_t>(r.bindings.size())); u32(static_cast<std::uint32_t>(r.inputs.size()));
    u32(static_cast<std::uint32_t>(r.compiler_warnings.size()));
    bytes.insert(bytes.end(), r.compiler_warnings.begin(), r.compiler_warnings.end());
    bytes.insert(bytes.end(), r.code.begin(), r.code.end());
    for (const Binding& b : r.bindings) { str(b.name); u32(static_cast<std::uint32_t>(b.kind)); u32(b.set); u32(b.slot); u32(b.count); u32(b.size); u32(b.writable ? 1u : 0u); u32(static_cast<std::uint32_t>(b.texture.shape) | static_cast<std::uint32_t>(b.texture.value) << 8); }
    for (const VertexInput& in : r.inputs) { str(in.semantic); u32(in.location); u32(in.components); }
    for (int i = 0; i < 3; ++i) u32(i < static_cast<int>(r.threadgroup.size()) ? r.threadgroup[static_cast<std::size_t>(i)] : 0);
    u32(r.shared_memory_bytes);
    u32(r.compute_storage_buffers);
    u32(r.compute_storage_images);
    u32(static_cast<std::uint32_t>(r.non_uniform.size()));
    for (const NonUniformAccess& a : r.non_uniform) { str(a.resource); u32(a.marked ? 1u : 0u); str(a.location); }
    // the GL section, only where a binding takes a sampler slot or the stage has outputs: every other entry keeps its bytes
    const bool sampled = std::any_of(r.bindings.begin(), r.bindings.end(), [](const Binding& b) { return b.sampler_slot != kNoSamplerSlot; });
    if (sampled || !r.outputs.empty()) {
        for (const Binding& b : r.bindings) u32(b.sampler_slot);
        u32(static_cast<std::uint32_t>(r.outputs.size()));
        for (const StageOutput& o : r.outputs) { str(o.name); u32(o.location); u32(o.components); }
    }
    return bytes;
}

std::vector<std::uint8_t> failed_entry(std::string_view diagnostics) {
    std::vector<std::uint8_t> bytes(8 + diagnostics.size());
    const std::uint32_t magic = kFailedMagic, n = static_cast<std::uint32_t>(diagnostics.size());
    std::memcpy(bytes.data(), &magic, 4);
    std::memcpy(bytes.data() + 4, &n, 4);
    if (n != 0) std::memcpy(bytes.data() + 8, diagnostics.data(), n);
    return bytes;
}

std::string key_hex(std::uint64_t key) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(key));
    return hex;
}

namespace {
std::atomic<std::uint64_t> g_missing_entry_requests{0};

std::string without_comments(const std::string& t) {
    std::string out;
    out.reserve(t.size());
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '/' && i + 1 < t.size() && t[i + 1] == '/') { while (i < t.size() && t[i] != '\n') ++i; out += '\n'; }
        else if (t[i] == '/' && i + 1 < t.size() && t[i + 1] == '*') { i += 2; while (i + 1 < t.size() && !(t[i] == '*' && t[i + 1] == '/')) ++i; ++i; out += ' '; }
        else out += t[i];
    }
    return out;
}

bool names_entry(const std::string& t, std::string_view entry) {
    if (t.find("##") != std::string::npos) return true;  // token pasting may build the name
    // any `entry(` counts, with or without a [shader] attribute (Slang also takes an entry whose stage the request names)
    for (std::size_t pos = t.find(entry); pos != std::string::npos; pos = t.find(entry, pos + 1)) {
        const bool word_start = pos == 0 || !(std::isalnum(static_cast<unsigned char>(t[pos - 1])) || t[pos - 1] == '_');
        std::size_t after = pos + entry.size();
        const bool word_end = after >= t.size() || !(std::isalnum(static_cast<unsigned char>(t[after])) || t[after] == '_');
        while (after < t.size() && (t[after] == ' ' || t[after] == '\t' || t[after] == '\n' || t[after] == '\r')) ++after;
        if (word_start && word_end && after < t.size() && (t[after] == '(' || t[after] == '<')) return true;  // a function or a generic one
    }
    return false;
}

template<typename Match>
bool visit_entry_sources(const std::string& raw, const Match& match, const std::string& dir, const std::vector<std::string>& search, const ShaderRoots& roots, int depth) {
    const std::string t = without_comments(raw);
    if (match(t)) return true;
    if (depth >= 4) return false;
    for (const IncludeReference& inc : include_references(t)) {
        std::string file, included;
        bool refused = false;
        if (find_include(inc, dir, search, roots, file, included, refused) && visit_entry_sources(included, match, folder_of(file), search, roots, depth + 1)) return true;
    }
    for (const ModuleReference& m : module_references(t)) {  // a file of the module, named by __include, declares entries of the module
        if (m.import_form) continue;
        std::vector<std::string> dirs{dir};
        dirs.insert(dirs.end(), search.begin(), search.end());
        if (is_absolute_path(m.name)) dirs = {std::string()};
        for (const auto module_candidates = module_files(m.name, false); const std::string& candidate : module_candidates.source) {
            for (const std::string& d : dirs) {
                std::string part;
                const std::string file = platform::join(d, candidate);
                if (roots.holds(file) && platform::read_text(file, part) && visit_entry_sources(part, match, folder_of(file), search, roots, depth + 1)) return true;
            }
        }
    }
    return false;
}

// Appends a key's first answer to the request log of `jage play --shader-requests`: key, ok, failed or missing, the request line. Source paths that differ can share a key.
void log_request(std::uint64_t key, std::string_view status, const CompileRequest& recorded) {
    std::lock_guard lock(g_log_mutex);
    if (g_request_log.empty()) return;
    CompileRequest identity = recorded;
    identity.site.clear();
    if (!g_logged.emplace(key, request_line(identity)).second) return;
    platform::AppendFile f;
    if (f.open(g_request_log)) (void)f.write(key_hex(key) + "\t" + std::string(status) + "\t" + request_line(recorded) + "\n");
}

// `text` is the source at `source_path`; a specialised generic entry (fsLit<3158144>) is declared as fsLit<...>(.
bool source_declares_entry(const std::string& text, const std::string& source_path, std::string_view entry, const std::vector<std::string>& search, const ShaderRoots& roots) {
    const auto base = entry.substr(0, entry.find('<'));
    return visit_entry_sources(text, [base](const std::string& t) { return names_entry(t, base); }, std::string(platform::parent_path(source_path)), search, roots, 0);
}
}  // namespace

bool detail::collect_entry_names(const CompileRequest& req, std::set<std::string>& names) {
    const auto platform_dir = platform_library(req.profile.empty() ? default_profile() : req.profile);
    const auto search = search_folders(req.search_paths, req.source_path, platform_dir);
    const auto roots = compile_roots(search, project_root());
    std::string text;
    if (!roots.holds(req.source_path) || !platform::read_text(req.source_path, text)) return false;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    const auto collect = [&](const std::string& t) {
        if (t.find("##") != std::string::npos) { names.insert("*"); return true; }
        for (auto i = t.find_first_of("(<"); i != std::string::npos; i = t.find_first_of("(<", i + 1)) {
            std::size_t end = i;
            while (end && space(t[end - 1])) --end;
            std::size_t first = end;
            while (first && word(t[first - 1])) --first;
            // a function's name stands behind its type, a called one behind an operator or a keyword
            std::size_t type = first;
            while (type && space(t[type - 1])) --type;
            if (first == end || type == 0) continue;
            std::size_t before = type;
            while (before && word(t[before - 1])) --before;
            const std::string_view kind = std::string_view(t).substr(before, type - before);
            if (kind.empty() ? t[type - 1] == '>' || t[type - 1] == ']' : kind != "return" && kind != "else" && kind != "in" && kind != "case") names.insert(t.substr(first, end - first));
        }
        return false;
    };
    (void)visit_entry_sources(text, collect, std::string(platform::parent_path(req.source_path)), search, roots, 0);
    return true;
}

std::string site_of(const std::source_location& where) {
    // the compiler's own spelling of the path: MSVC and clang-cl write backslashes, so cut at either separator
    const std::string_view path = where.file_name();
    const std::size_t cut = path.find_last_of("/\\");
    return std::string(cut == std::string_view::npos ? path : path.substr(cut + 1)) + ":" + std::to_string(where.line());
}

bool inside_shader_roots(std::string_view path, const std::vector<std::string>& folders) { return ShaderRoots(folders).holds(path); }
std::vector<bool> inside_shader_roots(std::span<const std::string> paths, const std::vector<std::string>& folders) {
    const ShaderRoots roots(folders);
    std::vector<bool> out;
    out.reserve(paths.size());
    for (const std::string& p : paths) out.push_back(roots.holds(p));
    return out;
}

std::vector<std::string> include_names(const std::string& text) {
    std::vector<std::string> out;
    for (IncludeReference& i : include_references(text)) out.push_back(std::move(i.name));
    return out;
}

bool project_shader_files(const platform::ResolvedRoot& project, std::string_view relative, std::vector<std::string>& files, std::string& error) {
    std::string source;
    if (!project.inside(relative, source, error)) return false;
    auto paths = library_search_paths(source);
    paths.insert(paths.begin(), folder_of(source));
    const std::string library = platform_library(default_profile());
    const auto search = search_folders(paths, source, library);
    KeyScan scan;
    std::string text;
    if (!source_key(source, search, compile_roots(search, project.resolved()), text, scan)) {
        error = scan.error.empty() ? "cannot read " + std::string(relative) : scan.error;
        return false;
    }
    const ShaderRoots libraries({engine_library_path(), dependency_library_path(), library});
    for (const auto& [path, contents] : scan.texts) {
        if (libraries.holds(path)) continue;
        std::string name, checked;
        if (!project.relative_of(path, name, error) || !project.inside(name, checked, error)) return false;
        files.push_back(std::move(name));
    }
    return true;
}

bool declares_entry(const std::string& source_path, std::string_view entry, const std::vector<std::string>& search_paths) {
    if (!backend::present()) {
        if (const auto index = detail::request_index(precompiled_directory())) return index->error.empty() && index->declares(source_path, entry);
    }
    std::string text;
    if (!platform::read_text(source_path, text)) return true;  // unreadable: the compile reports that
    return source_declares_entry(text, source_path, entry, search_paths, compile_roots(search_folders(search_paths, source_path, platform_library(default_profile())), project_root()));
}

std::uint64_t missing_entry_requests() noexcept { return g_missing_entry_requests.load(std::memory_order_relaxed); }

namespace {
// Answers found in the pack or the cache, by everything the key derives from: a repeat reads no source while every probe stats the same.
struct Remembered {
    CompileResult result;  // before the profile's rule
    std::vector<Probe> probes;
    std::shared_ptr<LaterCheck> later;  // the uniformity check the result was handed out before
};
std::mutex g_remembered_mutex;
std::map<std::string, std::shared_ptr<const Remembered>> g_remembered;
constexpr std::size_t kRememberedMax = 4096;
std::atomic<std::uint64_t> g_remembered_hits{0};

bool remembered(const std::string& identity, CompileResult& out, std::shared_ptr<LaterCheck>& later) {
    std::shared_ptr<const Remembered> found;
    {
        std::lock_guard lock(g_remembered_mutex);
        const auto it = g_remembered.find(identity);
        if (it == g_remembered.end()) return false;
        found = it->second;
    }
    for (const Probe& p : found->probes) if (!same_probe(p)) return false;
    out = found->result;
    later = found->later;
    g_remembered_hits.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void remember(const std::string& identity, const CompileResult& r, std::vector<Probe> probes, std::shared_ptr<LaterCheck> later = nullptr) {
    std::lock_guard lock(g_remembered_mutex);
    if (g_remembered.size() >= kRememberedMax) g_remembered.clear();
    g_remembered[identity] = std::make_shared<const Remembered>(Remembered{r, std::move(probes), std::move(later)});
}

// The answer whose check is made: with its accesses, or forgotten without a result.
void recall_checked(const std::string& identity, const LaterCheck* later, const CompileResult* checked) {
    std::lock_guard lock(g_remembered_mutex);
    const auto it = g_remembered.find(identity);
    if (it == g_remembered.end() || it->second->later.get() != later) return;
    if (checked == nullptr) { g_remembered.erase(it); return; }
    auto kept = std::make_shared<Remembered>(*it->second);
    kept->result.non_uniform = checked->non_uniform;
    kept->later = nullptr;
    it->second = std::move(kept);
}
}  // namespace

std::uint64_t remembered_answers() noexcept { return g_remembered_hits.load(std::memory_order_relaxed); }

namespace {

std::string format_undeclared_entry(const CompileRequest& req) {
    return "entry point '" + req.entry + "' (" + std::string(stage_name(req.stage)) + ") does not exist in " + std::string(platform::file_name(req.source_path)) + ", requested by " +
           (req.site.empty() ? std::string("an unknown call site") : req.site) + "; the request is not recorded and cannot be precompiled";
}

struct CompileOneOptions {
    bool log = true;
    bool silent = false;
    bool force_remember = false;
    KeyInputs* key_only = nullptr;  // set: the request's key and its inputs, nothing compiled or read
    const std::atomic<bool>* stop = nullptr;  // true: a wait for the shared store ends
    std::string_view dxc = JAGE_DXC_VERSION_TEXT;  // the release a dxil key names
    bool checked = false;      // the caller needs the uniformity check: one still to come is made first
    bool check_later = false;  // the uniformity check may follow the result (run_later_checks)
    bool stored_only = false;  // only what the pack or the cache holds: its miss is not recorded
};

std::string portable_path(const std::string& path);

// A file the key read, named as a request names it, never by a machine's path
std::string input_file_name(const std::string& path) {
    const std::string portable = portable_path(path);
    return is_absolute_path(portable) ? std::string(platform::file_name(path)) : portable;
}

bool effective_metal_quad_guard(const CompileRequest& req, const ProfileRules& rules) noexcept {
    const bool asked = req.metal_quad_guard == MetalQuadGuard::On ||
                       (req.metal_quad_guard == MetalQuadGuard::Default && (metal_quad_guard() || core::in_test_scene()));
    return asked && rules.metal_barycentrics;
}

std::string profile_rules_input(const ProfileRules& rules) {
    return "non-uniform " + std::to_string(static_cast<int>(rules.non_uniform_index)) + ", bindless " + std::to_string(static_cast<int>(rules.bindless_table));
}

bool metal_centroid(const CompileRequest& req, const KeyScan& scan) {
    return target_info(req.target).slang_target == "SLANG_METAL" && req.stage == Stage::Fragment &&
           std::any_of(scan.texts.begin(), scan.texts.end(), [](const auto& t) { return t.second.find("centroid") != std::string::npos; });
}

// A request's key, and in `named` its inputs by name, in a stable order (manual 07, "What the key holds"): one call takes an input into both.
std::uint64_t request_key(const CompileRequest& req, const std::string& profile, const ProfileRules& rules, bool quad_guard, const std::string& platform_dir,
                          const std::vector<std::string>& defines, const std::vector<std::string>& search, const KeyScan& scan, std::string_view dxc, std::vector<KeyInput>* named = nullptr) {
    std::uint64_t key = scan.key;
    const auto name = [&](std::string_view input, std::string_view value) { if (named != nullptr) named->push_back({std::string(input), std::string(value)}); };
    const auto take = [&](std::string_view input, std::string_view value, std::uint64_t hash) { key = core::hash_combine(key, hash); name(input, value); };
    const auto text = [&](std::string_view input, std::string_view value) { take(input, value, core::fnv1a64(value)); };
    const TargetInfo& target = target_info(req.target);
    name("engine", core::version_string());  // for the reader alone, as the profile's name below
    for (const auto& [input, value] : kKeyStart) name(input, value);
    if (named != nullptr) {
        std::vector<KeyInput> sources;
        for (const auto& [path, source] : scan.texts) sources.push_back({"source " + input_file_name(path), key_hex(core::fnv1a64(source))});
        std::sort(sources.begin(), sources.end(), [](const KeyInput& a, const KeyInput& b) { return a.name < b.name; });
        named->insert(named->end(), sources.begin(), sources.end());
    }
    if (!platform_dir.empty()) {
        const std::uint64_t library = platform_library_key(platform_dir);
        take("platform library", key_hex(library), library);
    }
    text("entry", req.entry);
    take("stage", stage_name(req.stage), static_cast<std::uint64_t>(req.stage) * 131u + static_cast<std::uint64_t>(req.target) * 17u + (req.debug_info ? 1u : 0u) + (req.optimize ? 2u : 0u));
    name("target", target.name);
    name("profile", profile);
    name("debug info", req.debug_info ? "on" : "off");
    name("optimize", req.optimize ? "on" : "off");
    take("profile rules", profile_rules_input(rules),
         static_cast<std::uint64_t>(rules.non_uniform_index) * 7u + static_cast<std::uint64_t>(rules.bindless_table) * 3u);
    if (const std::string row = keyed_row(target); !row.empty()) text("target row", row);
    if (target.code == core::ShaderCode::Dxil) text("dxc", dxc);
    if (target.vulkan_layout) text("vulkan", kVulkanVersion);
    if (target.code == core::ShaderCode::Metal && req.stage == Stage::Fragment) text("metal-fragment", quad_guard ? kMetalFragmentVersion : kMetalFragmentNoBaryVersion);
    if (target.spirv_to_metal) text("metal-via-spirv", kMetalViaSpirvVersion);
    if (metal_centroid(req, scan)) text("metal-centroid", kMetalCentroidVersion);
    if (target.spirv_to_glsl_es) text("glsl-es", kGlslEsVersion);
    if (target.indexed_slots) text("glsl-es-indexed", kGlslEsIndexedVersion);
    if (req.target == Target::Wgsl) text("wgsl", kWgslVersion);
    for (const std::string& d : defines) {
        const std::size_t eq = d.find('=');
        take("define " + d.substr(0, eq), eq == std::string::npos ? std::string("(set)") : d.substr(eq + 1), core::fnv1a64(d));
    }
    for (const std::string& w : req.disabled_warnings) take("disabled warning " + w, "on", core::fnv1a64("disable-warning:" + w));
    if (req.debug_info) {  // debug code names its sources, the list no machine's path
        const auto folder = [&](const std::string& path) { const std::uint64_t hash = core::fnv1a64("path:" + path); take("debug path", key_hex(hash), hash); };
        folder(platform::normalize(req.source_path));
        for (const std::string& d : search) folder(d);
    }
    return key;
}

// "<source> <entry> <stage> <target> profile <profile>": what pairs a request with the pack's entry for it, whatever its key
std::string request_identity(const CompileRequest& req, const std::string& profile) {
    return input_file_name(req.source_path) + " " + req.entry + " " + std::string(stage_name(req.stage)) + " " + std::string(target_name(req.target)) + " profile " + profile;
}

std::mutex g_pack_inputs_mutex;
std::string g_pack_inputs_dir;
std::vector<KeyInputs> g_pack_inputs;
bool g_pack_inputs_read = false;

bool parse_key_inputs(std::string_view text, std::vector<KeyInputs>& out) {
    core::json::Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe) || v.type() != core::json::Type::Object) return false;
    const core::json::Value* entries = v.find("entries");
    if (entries == nullptr || entries->type() != core::json::Type::Array) return false;
    for (const core::json::Value& e : entries->as_array()) {
        const core::json::Value *request = e.find("request"), *key = e.find("key"), *inputs = e.find("inputs");
        if (request == nullptr || key == nullptr || inputs == nullptr || inputs->type() != core::json::Type::Array) return false;
        KeyInputs k;
        k.request = request->as_string();
        k.key = std::strtoull(key->as_string().c_str(), nullptr, 16);
        for (const core::json::Value& i : inputs->as_array()) {
            const core::json::Value *name = i.find("name"), *value = i.find("value");
            if (name == nullptr || value == nullptr) return false;
            k.inputs.push_back({name->as_string(), value->as_string()});
        }
        out.push_back(std::move(k));
    }
    return true;
}

// What the pack in `dir` recorded for `identity`; false when it records nothing for it, `recorded` false when it holds no record at all
bool pack_inputs_for(const std::string& dir, const std::string& identity, KeyInputs& out, bool& recorded) {
    std::lock_guard lock(g_pack_inputs_mutex);
    if (!g_pack_inputs_read || g_pack_inputs_dir != dir) {
        g_pack_inputs.clear();
        g_pack_inputs_dir = dir;
        g_pack_inputs_read = true;
        std::string text;
        if (!platform::read_text(platform::join(dir, std::string(kKeyInputsFile)), text) || !parse_key_inputs(text, g_pack_inputs)) g_pack_inputs.clear();
    }
    recorded = !g_pack_inputs.empty();
    for (const KeyInputs& k : g_pack_inputs)
        if (k.request == identity) { out = k; return true; }
    return false;
}

// The inputs of two keys of one request that differ: a pair by name, then those only one side has
std::string differing_inputs(const std::vector<KeyInput>& pack, const std::vector<KeyInput>& here) {
    std::string out;
    const auto add = [&](const std::string& s) { out += (out.empty() ? "" : ", ") + s; };
    const auto find = [](const std::vector<KeyInput>& in, const std::string& name) { return std::find_if(in.begin(), in.end(), [&](const KeyInput& k) { return k.name == name; }); };
    for (const KeyInput& k : pack) {
        const auto h = find(here, k.name);
        if (h == here.end()) add(k.name + " " + k.value + " only in the pack");
        else if (h->value != k.value) add(k.name + ": " + k.value + " in the pack, " + h->value + " here");
    }
    for (const KeyInput& k : here)
        if (find(pack, k.name) == pack.end()) add(k.name + " " + k.value + " only here");
    return out;
}

struct CompileOneMeta {
    bool should_log = false;
    bool undeclared = false;
    std::vector<std::string> warnings;
    CompileRequest recorded;
    ProfileRules rules;
    CompileResult pre_rule_cached;
};

struct StageScan {
    std::string path, project, source;
    std::vector<std::string> search;
    KeyScan scan;
};

// What the stages of one source share, on one thread.
struct StageGroup {
    std::shared_ptr<StageScan> scan;
    std::shared_ptr<slang_boundary::Sessions> sessions = backend::open_sessions();
};

// The shared cache's key: every text and setting the local key hashes, in full and each with its length, and the pipeline's own text.
core::Sha256 shared_key(const CompileRequest& req, const ProfileRules& rules, bool quad_guard, const std::vector<std::string>& defines, const std::vector<std::string>& search, const KeyScan& scan, const std::string& dxc) {
    core::Sha256Stream stream;
    const auto add = [&stream](std::string_view text) {
        std::uint8_t size[8];
        for (int i = 0; i < 8; ++i) size[i] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(text.size()) >> (8 * i));
        stream.update(std::span<const std::uint8_t>(size));
        stream.update(text);
    };
    const auto list = [&add](const std::vector<std::string>& texts) {
        add(std::to_string(texts.size()));
        for (const std::string& t : texts) add(t);
    };
    add("jage compiled shader");
    add(kPipelineInputs);
    add(dxc);
    add(req.entry);
    add(stage_name(req.stage));
    add(target_name(req.target));
    add(req.optimize ? "optimized" : "as written");
    add(std::to_string(static_cast<int>(rules.non_uniform_index)) + " " + std::to_string(static_cast<int>(rules.bindless_table)));
    if (target_info(req.target).code == core::ShaderCode::Metal && req.stage == Stage::Fragment) add(quad_guard ? kMetalFragmentVersion : kMetalFragmentNoBaryVersion);
    if (metal_centroid(req, scan)) add(kMetalCentroidVersion);
    list(defines);
    list(req.disabled_warnings);
    for (const KeyScan::Reference& f : scan.references) {
        add(f.name);
        const auto text = scan.texts.find(f.path);
        if (text == scan.texts.end()) continue;
        add(portable_name(f.path, search));
        add(text->second);
    }
    return stream.finish();
}

// What the uniformity check of a result that was handed out still needs, and the entry it ends in.
struct LaterCheck {
    enum class State : std::uint8_t { Waits, Runs, Made, Dropped };
    CompileRequest request;
    std::shared_ptr<const StageScan> inputs;
    std::vector<std::string> search, defines, spirv_defines;
    ShaderRoots roots;
    ProfileRules rules;
    bool quad_guard = false;
    bool shared_open = false;  // the store takes what this machine compiles
    core::Sha256 shared_name;
    std::string identity, cache_file;
    InFlightKey key;
    std::shared_ptr<InFlight> claim;  // until it is made or dropped
    CompileResult checked;            // once Made: the result with its accesses, or the check's failure
    State state = State::Waits;       // under g_inflight_mutex
};

void share_entry(const CompileRequest& req, const core::Sha256& name, const std::atomic<bool>* stop, SharedStore& store, const std::vector<std::uint8_t>& written) {
    JAGE_PROFILE_ZONE("shared-shader-write", "shaders");
    const core::LoadWait held("a compiled shader handed to the cache server", req.entry + " of " + std::string(platform::file_name(req.source_path)));
    if (store.store(name, stop, shared_entry(name, written))) g_shared_stored.fetch_add(1, std::memory_order_relaxed);
}

// True the first time while checks wait: one mistake fails every stage and source that reads it with the same text but for the entry's name.
bool first_told(std::string text, const std::string& entry) {
    for (std::size_t at = text.find(entry); !entry.empty() && at != std::string::npos; at = text.find(entry, at)) text.erase(at, entry.size());
    const std::lock_guard lock(g_inflight_mutex);
    return g_told_failures.insert(std::move(text)).second;
}

// Makes the check, tells what it finds unless the caller does, and writes the entry; whoever set the state to Runs calls it.
void finish_check(LaterCheck& c, slang_boundary::Sessions* sessions, bool caller_tells = false) {
    JAGE_PROFILE_ZONE("shader-check", "shaders");
    CompileResult raw = c.claim->raw;
    const backend::Miss miss{&c.request, &c.inputs->source, &c.inputs->scan.texts, &c.search, &c.roots, &c.defines, &c.spirv_defines, c.rules, c.quad_guard, false, sessions};
    std::vector<std::uint8_t> written;
    const bool ok = backend::check(miss, raw);
    if (ok) {
        CompileResult finding;
        finding.non_uniform = raw.non_uniform;
        apply_uniformity(c.request, c.rules, finding, caller_tells, nullptr);
        written = compiled_entry(raw);
        cache_write(c.cache_file, written, target_info(c.request.target).code == core::ShaderCode::Dxil ? dxc_identity() : std::string());
    } else {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, platform::parent_path(c.cache_file), platform::EngineFolderOnly{});
        (void)platform::remove_file(unchecked_of(c.cache_file));
    }
    if (!ok && !caller_tells && first_told(raw.diagnostics, c.request.entry)) {
        core::emit(core::Severity::Error, "shaders", std::string(platform::file_name(c.request.source_path)) + " " + c.request.entry + " is in use, but its uniformity check failed, so it is not kept and a build refuses it: " + raw.diagnostics);
    }
    recall_checked(c.identity, &c, ok ? &raw : nullptr);
    {
        const std::lock_guard lock(g_inflight_mutex);
        c.checked = std::move(raw);
        c.state = LaterCheck::State::Made;
        c.claim = nullptr;
        g_inflight.erase(c.key);
    }
    g_inflight_cv.notify_all();
    if (SharedStore* shared = g_shared_store.load(std::memory_order_acquire); shared != nullptr && c.shared_open && !written.empty()) share_entry(c.request, c.shared_name, nullptr, *shared, written);
}

// The check of a result somebody needs checked is made now, here unless another thread is at it; false: it was dropped.
bool settle(const std::shared_ptr<LaterCheck>& c, slang_boundary::Sessions* sessions) {
    {
        std::unique_lock lock(g_inflight_mutex);
        if (c->state != LaterCheck::State::Waits) {
            if (c->state == LaterCheck::State::Runs) {
                const core::LoadWait held("the uniformity check of a shader stage another thread makes");
                g_inflight_cv.wait(lock, [&] { return c->state != LaterCheck::State::Runs; });
            }
            return c->state == LaterCheck::State::Made;
        }
        std::erase(g_later_checks, c);
        c->state = LaterCheck::State::Runs;
    }
    finish_check(*c, sessions, true);
    return true;
}

// The remembered answer of a request, with its check when the caller needs it.
bool answered(const std::string& identity, bool checked, slang_boundary::Sessions* sessions, CompileResult& r) {
    for (;;) {
        std::shared_ptr<LaterCheck> later;
        if (!remembered(identity, r, later)) return false;
        if (later == nullptr || !checked) return true;
        (void)settle(later, sessions);  // from here on the answer stands with its accesses, or is forgotten
    }
}

CompileResult compile_one(const CompileRequest& req, const CompileOneOptions& opts, CompileOneMeta* meta, StageGroup* group = nullptr) {
    JAGE_PROFILE_ZONE("compile", "shaders");
    CompileResult r;
    // the GLSL ES forms and WGSL are the slots profile's code: the one pairs with the other only
    const bool slots_target = slots_only(req.target);
    const std::string profile = req.profile.empty() ? (slots_target ? std::string(kSlotsProfile) : default_profile()) : req.profile;
    if (slots_target != (profile == kSlotsProfile)) {
        r.diagnostics = "error: the target " + std::string(target_name(req.target)) + " compiles in the profile 'slots' and the profile 'slots' for the targets glsl-es, glsl-es-indexed and wgsl only (manual 07, \"Texture slots\"); the request asks for " + std::string(target_name(req.target)) + " in '" + profile + "'\n";
        return r;
    }
    ProfileRules rules = profile_rules(profile);
    // WebGPU guarantees 64 KiB a uniform buffer, OpenGL ES 16 KiB
    if (req.target == Target::Wgsl && rules.max_constant_buffer_bytes != 0) rules.max_constant_buffer_bytes = kWgslConstantBufferBytes;
    // a port's limits of the profile, from its platform data; a diagnostic, not part of the key
    if (const std::string why = apply_platform_limits(profile, rules); !why.empty()) { r.diagnostics = "error: " + why + "\n"; return r; }
    const bool quad_guard = effective_metal_quad_guard(req, rules);
    CompileRequest recorded = req;
    recorded.profile = profile;
    recorded.metal_quad_guard = quad_guard ? MetalQuadGuard::On : MetalQuadGuard::Off;
    // a built game's pack answers alone where the program has no compiler: a file of the user's cache never stands in for a signed entry
    const std::string precompiled = precompiled_directory();
    const auto index = !backend::present() && opts.key_only == nullptr ? detail::request_index(precompiled) : nullptr;
    if (index && !index->error.empty()) {
        r.diagnostics = index->error;
        return r;
    }
    const std::string platform_dir = platform_library(profile);
    const bool platform_library_used = !platform_dir.empty();
    const std::vector<std::string> search = search_folders(req.search_paths, req.source_path, platform_dir);  // one spelling, so the key does not depend on how a path is written
    std::vector<std::string> defines = effective_defines(req, req.target, rules, platform_library_used);
    const std::string project = project_root();
    slang_boundary::Sessions* const sessions = group != nullptr ? group->sessions.get() : nullptr;
    std::vector<std::string>* deferred = meta != nullptr ? &meta->warnings : nullptr;
    // a platform library's files are keyed apart from the probes, so its answers are derived each time
    std::string identity;
    if (!index && !platform_library_used && !req.debug_info && opts.key_only == nullptr) {
        identity = profile + '\n' + req.source_path + '\n' + req.entry + '\n' + std::to_string(static_cast<int>(req.stage)) + ' ' + std::to_string(static_cast<int>(req.target)) + ' ' +
                   (req.optimize ? "o" : "-") + (quad_guard ? "b" : "-") + ' ' + std::to_string(rules.max_constant_buffers) + '\n' + precompiled_directory() + '\n' + cache_directory() + '\n' + shipped_directory() + '\n' + (backend::present() ? "slang" : "pack");
        for (const std::string& d : defines) identity += "\nD" + std::to_string(d.size()) + ":" + d;
        for (const std::string& d : search) identity += "\nS" + std::to_string(d.size()) + ":" + d;
        for (const std::string& w : req.disabled_warnings) identity += "\nW" + std::to_string(w.size()) + ":" + w;
        identity += "\nR" + std::to_string(project.size()) + ":" + project;
        if (answered(identity, opts.checked, sessions, r)) {
            if (r.ok && precompiled_directory().empty()) touch_cache_blob_once(platform::join(cache_directory(), key_hex(r.key) + ".bin"), r.key);
            CompileResult pre_rule = r;
            apply_rule(req, rules, r, opts.silent, deferred);
            if (meta != nullptr) {
                meta->should_log = true;
                meta->recorded = recorded;
                meta->rules = rules;
                if (r.ok) meta->pre_rule_cached = std::move(pre_rule);
            }
            if (opts.log) log_request(r.key, r.ok ? "ok" : "failed", recorded);  // a census after the answer was remembered still lists it
            return r;
        }
    }
    const bool inside = index || [&] {
        const GeneratedSource generated(req.source_path);
        return source_roots(req.search_paths, platform_dir, project).holds(req.source_path);
    }();
    if (!inside) {
        r.diagnostics = "error: shader \"" + std::string(platform::file_name(req.source_path)) + "\" is outside the shader roots: a compile's source lies below the engine's shader library, the generated shader graphs, its search folders" + (project.empty() ? "" : " or the project") + " (manual 07, \"Shader roots\")";
        return r;
    }
    const ShaderRoots roots = index ? ShaderRoots{} : [&] {
        const GeneratedSource generated(req.source_path);
        return compile_roots(search, project);
    }();
    const bool scanned = group != nullptr && group->scan != nullptr && group->scan->path == req.source_path && group->scan->project == project && group->scan->search == search;
    const std::shared_ptr<StageScan> inputs = scanned ? group->scan : std::make_shared<StageScan>();
    auto& source = inputs->source;
    auto& scan = inputs->scan;
    std::uint64_t key = 0;
    SlotSplit split;
    const bool indexed_miss = index && !index->lookup(recorded, key);
    const auto key_of = [&](std::vector<KeyInput>* named) { return request_key(req, profile, rules, quad_guard, index ? std::string() : platform_dir, defines, search, scan, opts.dxc, named); };
    if (!index) {
        if (!scanned) {
            if (!source_key(req.source_path, search, roots, source, scan)) { r.diagnostics = scan.error.empty() ? "cannot read " + req.source_path : scan.error; return r; }
            inputs->path = req.source_path;
            inputs->project = project;
            inputs->search = search;
            if (group != nullptr) group->scan = inputs;
        }
        if (rules.bindless_table == BindlessTable::Slots) {
            std::string why;
            if (!slot_split(source, split, why, req.target == Target::Wgsl)) { r.diagnostics = "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + why + "\n"; return r; }
            add_slot_split(defines, split);
        }
        key = key_of(nullptr);
    }
    const auto probes = [&] { return group != nullptr ? scan.probes : std::move(scan.probes); };
    r.key = key;
    if (opts.key_only != nullptr) {
        *opts.key_only = KeyInputs{request_identity(req, profile), key, {}};
        (void)key_of(&opts.key_only->inputs);
        r.ok = true;
        return r;
    }
    const std::string hex = key_hex(key);
    const std::string cache_dir = cache_directory();
    const Entry entry = indexed_miss ? Entry::None : stored_entry(precompiled, cache_dir, hex + ".bin", r);
    if (entry == Entry::Failed) {
        r.from_cache = true;
        if (meta != nullptr) { meta->should_log = true; meta->recorded = recorded; meta->rules = rules; }
        if (opts.log) log_request(key, "failed", recorded);
        return r;
    }
    if (entry == Entry::Compiled) {
        r.ok = true;
        r.from_cache = true;
        if (const std::string excess = constant_buffer_excess(r.bindings, rules.max_constant_buffers); !excess.empty()) {
            r.ok = false;
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
        }
        if (const std::string excess = constant_buffer_bytes_excess(r.bindings, rules.max_constant_buffer_bytes); !excess.empty()) {
            r.ok = false;
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
        }
        if (!identity.empty()) remember(identity, r, probes());
        CompileResult pre_rule = r;
        apply_rule(req, rules, r, opts.silent, deferred);  // a cached result carries its findings: the warning repeats, an error never reaches the cache
        if (meta != nullptr) {
            meta->should_log = true;
            meta->recorded = recorded;
            meta->rules = rules;
            if (r.ok) meta->pre_rule_cached = std::move(pre_rule);
        }
        if (opts.log) log_request(key, r.ok ? "ok" : "failed", recorded);
        return r;
    }

    // an entry the file does not declare can never compile: report the site, never record a miss
    if (index ? indexed_miss && index->undeclared(req.source_path, req.entry) : !source_declares_entry(source, req.source_path, req.entry, search, roots)) {
        if (!opts.silent) g_missing_entry_requests.fetch_add(1, std::memory_order_relaxed);
        r.diagnostics = format_undeclared_entry(req);
        if (meta != nullptr) { meta->undeclared = true; meta->should_log = false; meta->recorded = recorded; meta->rules = rules; }
        return r;
    }

    if (!backend::present()) {
        for (std::size_t form = 0; form < std::min<std::size_t>(req.other_forms.size(), 32); ++form) {
            if (req.other_forms[form] == req.defines) continue;  // the one that lacks
            if (const std::size_t same = static_cast<std::size_t>(std::ranges::find(req.other_forms, req.other_forms[form]) - req.other_forms.begin()); same < form) {
                r.other_forms |= (r.other_forms >> same & 1u) << form;
                continue;
            }
            CompileRequest other = req;
            other.defines = req.other_forms[form];
            other.other_forms.clear();
            CompileOneOptions quiet = opts;
            quiet.log = false;
            quiet.stored_only = true;
            if (compile_one(other, quiet, nullptr).ok) r.other_forms |= 1u << form;
        }
        if (r.other_forms != 0) {
            r.missing = true;
            r.diagnostics = "the pack holds " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " in another form";
            return r;
        }
        if (opts.stored_only) return r;
        if (req.debug_info) {
            r.diagnostics = "a debug compile of " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " needs the shader compiler: this program carries none and debug code is keyed by the source paths of the machine that compiled it; the request is not recorded";
            return r;
        }
        // no compiler: record the miss for `jage shader-precompile` on a host with Slang, and tell the program once per key
        const std::string line = request_line(recorded);
        const std::string missing_file = platform::join(cache_dir, "missing.txt");
        MissHandler handler = nullptr;
        void* user = nullptr;
        bool first = false;
        {
            std::lock_guard lock(g_missing_mutex);
            first = g_missed_keys.insert(key).second;
            handler = g_miss_handler;
            user = g_miss_user;
            if (first && g_missing.insert(line).second) {
                // merge the misses on disk right before each rewrite so concurrent processes keep each other's lines
                const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, cache_dir, platform::EngineFolderOnly{});
                std::string earlier;
                if (platform::read_text(missing_file, earlier)) {
                    std::size_t b = 0;
                    while (b < earlier.size()) {
                        std::size_t e = earlier.find('\n', b);
                        if (e == std::string::npos) e = earlier.size();
                        std::string l = earlier.substr(b, e - b);
                        while (!l.empty() && l.back() == '\r') l.pop_back();
                        if (!l.empty()) g_missing.insert(std::move(l));
                        b = e + 1;
                    }
                }
                std::string text;
                for (const std::string& l : g_missing) text += l + "\n";
                (void)platform::create_directories(cache_dir);
                (void)platform::write_text(missing_file, text);
            }
        }
        g_cache_misses.fetch_add(1, std::memory_order_relaxed);
        if (opts.log) log_request(key, "missing", recorded);
        r.missing = true;
        r.diagnostics = "no precompiled shader for " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " (" + std::string(target_name(req.target)) + ", profile '" + profile + (indexed_miss ? "', request digest " : "', key ") + hex +
                        "): this program carries no shader compiler; the request is recorded in " + missing_file + " for jage shader-precompile";
        // what the pack was built from for this request, against what this program asks with
        if (index && !indexed_miss) {
            r.diagnostics += "; the indexed shader did not read";
        } else if (KeyInputs packed; !precompiled.empty()) {
            bool recorded_any = false;
            const std::string asked = request_identity(req, profile);
            if (pack_inputs_for(precompiled, asked, packed, recorded_any)) {
                if (index) std::erase_if(packed.inputs, [](const KeyInput& k) { return k.name.starts_with("source ") || k.name.starts_with("define JAGE_SLOTS_") || k.name == "platform library"; });
                std::vector<KeyInput> here;
                (void)key_of(&here);
                const std::string differ = differing_inputs(packed.inputs, here);
                r.diagnostics += "; the pack holds key " + key_hex(packed.key) + " for this request, and the key inputs that differ are " + (differ.empty() ? std::string("none it records") : differ);
            } else if (index || recorded_any) {
                r.diagnostics += "; the pack holds no entry for this request";
            }
        }
        if (first) {
            core::emit(core::Severity::Error, "shaders", r.diagnostics);
            if (handler != nullptr) handler(line, user);
        }
        return r;
    }
    const std::string cache_file = platform::join(cache_dir, hex + ".bin");
    // the uniformity pass reads the table form: the slots form has no access chain into a table for it to follow
    const std::vector<std::string> spirv_defines = effective_defines(req, Target::Spirv, rules.bindless_table == BindlessTable::Slots ? profile_rules("low") : rules, platform_library_used);
    const InFlightKey ik{key, rules.max_constant_buffers, rules.max_constant_buffer_bytes, rules.storage_textures};
    std::shared_ptr<InFlight> mine;
    std::shared_ptr<InFlight> pending;
    while (mine == nullptr && pending == nullptr) {
        {
            std::unique_lock lock(g_inflight_mutex);
            if (const auto it = g_inflight.find(ik); it != g_inflight.end()) {
                pending = it->second;
                if (!pending->done) {
                    const core::LoadWait held("a shader stage another thread compiles");
                    g_inflight_cv.wait(lock, [&] { return pending->done; });
                }
            } else {
                mine = std::make_shared<InFlight>();
                g_inflight.emplace(ik, mine);
            }
        }
        if (pending != nullptr && pending->later != nullptr && opts.checked && !settle(pending->later, sessions)) pending = nullptr;
    }
    if (pending != nullptr) {
        const bool unchecked = pending->later != nullptr && !opts.checked;
        r = pending->later != nullptr && opts.checked ? pending->later->checked : pending->raw;
        if (r.ok) {
            r.diagnostics = r.compiler_warnings;
            CompileResult pre_rule = r;
            pre_rule.from_cache = true;
            apply_rule(req, rules, r, opts.silent, deferred);
            r.from_cache = r.ok;
            if (r.ok && !identity.empty() && !unchecked) remember(identity, pre_rule, probes());
            if (meta != nullptr && r.ok) meta->pre_rule_cached = std::move(pre_rule);
        }
        if (meta != nullptr) { meta->should_log = true; meta->recorded = recorded; meta->rules = rules; }
        if (opts.log) log_request(key, r.ok ? "ok" : "failed", recorded);
        return r;
    }
    // debug code names this machine's paths, and a platform library's code stays on the machine that holds the library
    SharedStore* shared = req.debug_info || platform_library_used ? nullptr : g_shared_store.load(std::memory_order_acquire);
    core::Sha256 shared_name;
    bool shared_open = false;  // the store takes what this machine compiles
    // Re-check disk cache after claiming in-flight ownership to close the TOCTOU window with a just-finished compile.
    {
        CompileResult hit;
        hit.key = key;
        Entry recheck = stored_entry(precompiled, cache_dir, hex + ".bin", hit);
        bool from_shared = false;
        std::string dxc;  // DXIL is as good as the DXC that made it: without knowing which, it stays on this machine
        bool ask = recheck == Entry::None && shared != nullptr && shared->answers();
        if (ask && target_info(req.target).code == core::ShaderCode::Dxil && (dxc = dxc_identity()).empty()) ask = false;
        if (ask) {
            shared_name = shared_key(req, rules, quad_guard, defines, search, scan, dxc);
            bool refused = false;
            const core::LoadWait held("a compiled shader from the cache server", req.entry + " of " + std::string(platform::file_name(req.source_path)));
            recheck = shared_read(*shared, shared_name, opts.stop, cache_file, dxc, hit, refused);
            from_shared = recheck == Entry::Compiled;
            shared_open = !from_shared && !refused;
        }
        if (recheck == Entry::Failed || recheck == Entry::Compiled) {
            if (recheck == Entry::Compiled) {
                hit.ok = true;
                if (const std::string excess = constant_buffer_excess(hit.bindings, rules.max_constant_buffers); !excess.empty()) {
                    hit.ok = false;
                    hit.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
                }
                if (const std::string excess = constant_buffer_bytes_excess(hit.bindings, rules.max_constant_buffer_bytes); !excess.empty()) {
                    hit.ok = false;
                    hit.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
                }
            }
            {
                const std::lock_guard lock(g_inflight_mutex);
                mine->raw = hit;
                mine->done = true;
                g_inflight.erase(ik);
            }
            g_inflight_cv.notify_all();
            r = std::move(hit);
            r.from_cache = true;
            if (recheck == Entry::Compiled) {
                if (!identity.empty()) remember(identity, r, probes());
                CompileResult pre_rule = r;
                apply_rule(req, rules, r, opts.silent, deferred);
                if (meta != nullptr && r.ok) meta->pre_rule_cached = std::move(pre_rule);
            }
            r.from_shared = from_shared;
            if (meta != nullptr) { meta->should_log = true; meta->recorded = recorded; meta->rules = rules; }
            if (opts.log) log_request(key, r.ok ? "ok" : "failed", recorded);
            return r;
        }
    }
    CompileResult raw;
    raw.key = key;
    // compute reads its limits from the check, an error rule ends the compile, and Vulkan's code is the SPIR-V the check reads
    const bool later = opts.check_later && req.stage != Stage::Compute && rules.non_uniform_index == RuleSeverity::Warning && !target_info(req.target).vulkan_layout;
    const backend::Miss miss{&req, &source, &scan.texts, &search, &roots, &defines, &spirv_defines, rules, quad_guard, later, sessions};
    // what a run before this one handed out and did not get to check; the limits are not in the key
    const bool kept = later && unchecked_read(unchecked_of(cache_file), raw) && constant_buffer_excess(raw.bindings, rules.max_constant_buffers).empty() &&
                      constant_buffer_bytes_excess(raw.bindings, rules.max_constant_buffer_bytes).empty();
    if (kept) {
        raw.ok = true;
    } else {
        raw = CompileResult{};
        raw.key = key;
        g_compiled_here.fetch_add(1, std::memory_order_relaxed);
        if (platform::progress_steps_on()) platform::progress_step("compile " + std::string(platform::file_name(req.source_path)) + " " + req.entry);
        backend::compile(miss, raw);
    }
    if (!raw.ok && rules.bindless_table == BindlessTable::Slots) add_missing_units(req, split, raw);
    if (raw.ok && !kept) raw.diagnostics = raw.compiler_warnings = portable_warnings(std::move(raw.diagnostics), scan, search);
    r = raw;
    r.from_cache = kept;
    std::vector<std::uint8_t> written;
    std::shared_ptr<LaterCheck> check;
    if (r.ok) {
        apply_rule(req, rules, r, opts.silent, deferred);
        if (r.ok && later) {
            check = std::make_shared<LaterCheck>();
            check->request = req;
            check->inputs = inputs;
            check->search = search;
            check->defines = defines;
            check->spirv_defines = spirv_defines;
            check->roots = roots;
            check->rules = rules;
            check->quad_guard = quad_guard;
            check->shared_open = shared_open && !kept;  // the store takes only what this run compiled
            check->shared_name = shared_name;
            check->identity = identity;
            check->cache_file = cache_file;
            check->key = ik;
            check->claim = mine;
            if (!kept) unchecked_write(unchecked_of(cache_file), compiled_entry(raw), target_info(req.target).code == core::ShaderCode::Dxil ? dxc_identity() : std::string());
        } else if (r.ok) {
            written = compiled_entry(r);
            cache_write(cache_file, written, target_info(req.target).code == core::ShaderCode::Dxil ? dxc_identity() : std::string());
            CompileResult pre_rule = raw;
            pre_rule.from_cache = true;
            if (opts.force_remember && !identity.empty()) remember(identity, pre_rule, probes());
            if (meta != nullptr) meta->pre_rule_cached = std::move(pre_rule);
        }
    }
    {
        const std::lock_guard lock(g_inflight_mutex);
        mine->raw = std::move(raw);
        mine->done = true;
        if (check != nullptr) {
            if (!identity.empty()) {
                CompileResult answer = mine->raw;
                answer.from_cache = true;
                remember(identity, answer, probes(), check);
            }
            mine->later = check;
            g_later_checks.push_back(std::move(check));
        } else {
            g_inflight.erase(ik);
        }
    }
    g_inflight_cv.notify_all();
    if (shared_open && !written.empty()) share_entry(req, shared_name, opts.stop, *shared, written);
    if (meta != nullptr) { meta->should_log = true; meta->recorded = recorded; meta->rules = rules; }
    if (opts.log) log_request(key, r.ok ? "ok" : "failed", recorded);
    return r;
}

struct RequestIdentity {
    const CompileRequest* req = nullptr;
    bool operator<(const RequestIdentity& o) const noexcept { return RequestLess{}(*req, *o.req); }
};

std::uint64_t source_size_of(const std::string& path, std::map<std::string, std::uint64_t>& sizes) {
    if (const auto it = sizes.find(path); it != sizes.end()) return it->second;
    platform::FileInfo info;
    const std::uint64_t sz = platform::stat(path, info) ? info.size : 0u;
    sizes.emplace(path, sz);
    return sz;
}

// Requests one checked session serves are equal here: they differ in their entry alone.
struct SessionLess {
    bool operator()(const CompileRequest* a, const CompileRequest* b) const noexcept {
        const auto all = [](const CompileRequest& q) { return std::tie(q.source_path, q.target, q.profile, q.debug_info, q.optimize, q.defines, q.search_paths, q.disabled_warnings); };
        const auto d3d_vertex = [](const CompileRequest& q) { return q.stage == Stage::Vertex && (q.target == Target::Dxil || q.target == Target::Hlsl); };
        if (all(*a) != all(*b)) return all(*a) < all(*b);
        return !d3d_vertex(*a) && d3d_vertex(*b);
    }
};

// Requests one thread takes together, by their places in the batch.
struct Chunk {
    std::vector<std::size_t> places;
    std::uint64_t bytes = 0;  // of the sources they read
};

// The places in chunks one session serves each, the largest first; as many as keep every worker busy.
std::vector<Chunk> chunks_of(std::span<const CompileRequest> requests, std::span<const std::size_t> places, unsigned workers) {
    const std::size_t most = std::clamp<std::size_t>((places.size() + workers - 1) / std::max(1u, workers), 1, 16);
    std::vector<Chunk> chunks;
    std::map<const CompileRequest*, std::size_t, SessionLess> filling;
    std::map<std::string, std::uint64_t> sizes;
    for (const std::size_t at : places) {
        const auto it = filling.try_emplace(&requests[at], chunks.size()).first;
        if (it->second < chunks.size() && chunks[it->second].places.size() >= most) it->second = chunks.size();
        if (it->second == chunks.size()) chunks.emplace_back();
        chunks[it->second].places.push_back(at);
        chunks[it->second].bytes += source_size_of(requests[at].source_path, sizes);
    }
    std::stable_sort(chunks.begin(), chunks.end(), [](const Chunk& a, const Chunk& b) { return a.bytes > b.bytes; });
    return chunks;
}

// each request once
std::vector<std::size_t> unique_places(std::span<const CompileRequest> requests) {
    std::vector<std::size_t> unique;
    std::set<RequestIdentity> seen;
    for (std::size_t i = 0; i < requests.size(); ++i)
        if (seen.insert(RequestIdentity{&requests[i]}).second) unique.push_back(i);
    return unique;
}

unsigned batch_workers(std::size_t requests) {
    const unsigned pool = jobs::started() ? std::max(1u, jobs::worker_count()) : 1u;
    return static_cast<unsigned>(std::min<std::size_t>({pool, requests, backend::kMaxCompileWorkers}));
}

// Under g_inflight_mutex: the first check that waits and `takes`; its state is Runs from here on.
template <typename Takes> std::shared_ptr<LaterCheck> claim_check(const Takes& takes) {
    const auto it = std::find_if(g_later_checks.begin(), g_later_checks.end(), takes);
    if (it == g_later_checks.end()) return nullptr;
    std::shared_ptr<LaterCheck> c = std::move(*it);
    g_later_checks.erase(it);
    c->state = LaterCheck::State::Runs;
    return c;
}

// Under g_inflight_mutex: no thread is at this check's source.
bool free_source(const std::shared_ptr<LaterCheck>& c) { return std::ranges::find(g_checked_sources, c->request.source_path) == g_checked_sources.end(); }

}  // namespace

ChecksFollow::ChecksFollow() noexcept { ++t_checks_follow; }
ChecksFollow::~ChecksFollow() noexcept { --t_checks_follow; }
UncheckedAnswers::UncheckedAnswers() noexcept { ++t_unchecked_answers; }
UncheckedAnswers::~UncheckedAnswers() noexcept { --t_unchecked_answers; }

namespace {
CompileOneOptions options_of_scope() noexcept {
    CompileOneOptions options;
    options.check_later = t_checks_follow != 0;
    options.checked = t_checks_follow == 0 && t_unchecked_answers == 0;
    return options;
}
}  // namespace

bool run_later_checks(const std::function<bool()>& stop) {
    std::shared_ptr<LaterCheck> c;
    {
        const std::lock_guard lock(g_inflight_mutex);
        c = claim_check(free_source);
        if (c == nullptr) return false;
        g_checked_sources.push_back(c->request.source_path);
    }
    const std::string source = c->request.source_path;
    {
        const std::shared_ptr<slang_boundary::Sessions> sessions = backend::open_sessions();
        while (c != nullptr) {
            finish_check(*c, sessions.get());
            const std::shared_ptr<LaterCheck> made = std::exchange(c, nullptr);
            if (stop && stop()) break;
            const auto of_source = [&](const std::shared_ptr<LaterCheck>& w) { return w->request.source_path == source; };
            const std::lock_guard lock(g_inflight_mutex);
            // what the open session serves goes first
            c = claim_check([&](const std::shared_ptr<LaterCheck>& w) { return of_source(w) && w->spirv_defines == made->spirv_defines && w->request.disabled_warnings == made->request.disabled_warnings; });
            if (c == nullptr) c = claim_check(of_source);
        }
    }
    const std::lock_guard lock(g_inflight_mutex);
    g_checked_sources.erase(std::ranges::find(g_checked_sources, source));
    if (g_later_checks.empty() && g_checked_sources.empty()) g_told_failures.clear();
    return true;
}

std::size_t later_checks() noexcept {
    const std::lock_guard lock(g_inflight_mutex);
    return g_later_checks.size();
}

bool later_check_waits() noexcept {
    const std::lock_guard lock(g_inflight_mutex);
    return std::ranges::any_of(g_later_checks, free_source);
}

void drop_later_checks() noexcept {
    std::deque<std::shared_ptr<LaterCheck>> dropped;
    {
        const std::lock_guard lock(g_inflight_mutex);
        dropped.swap(g_later_checks);
        for (const auto& c : dropped) c->state = LaterCheck::State::Runs;
    }
    if (dropped.empty()) return;
    for (const auto& c : dropped) recall_checked(c->identity, c.get(), nullptr);
    {
        const std::lock_guard lock(g_inflight_mutex);
        for (const auto& c : dropped) {
            c->state = LaterCheck::State::Dropped;
            c->claim = nullptr;
            g_inflight.erase(c->key);
        }
    }
    g_inflight_cv.notify_all();
}

CompileResult compile(const CompileRequest& req) { return compile_one(req, options_of_scope(), nullptr); }
bool answers(const CompileRequest& req) {
    if (backend::present()) return true;
    CompileOneOptions quiet;
    quiet.log = false;
    quiet.silent = true;
    quiet.stored_only = true;
    return compile_one(req, quiet, nullptr).ok;
}

std::vector<CompileResult> compile_stages(std::span<const CompileRequest> requests) {
    StageGroup group;
    const CompileOneOptions options = options_of_scope();
    std::map<const CompileRequest*, std::size_t, SessionLess> first;
    std::vector<std::pair<std::size_t, std::size_t>> order;  // those one session serves behind the first of them
    for (std::size_t i = 0; i < requests.size(); ++i) order.emplace_back(first.try_emplace(&requests[i], i).first->second, i);
    std::ranges::sort(order);
    std::vector<CompileResult> results(requests.size());
    for (const auto& [together, i] : order) results[i] = compile_one(requests[i], options, nullptr, &group);
    return results;
}

bool key_inputs(const CompileRequest& req, KeyInputs& out, std::string& error, std::string_view dxc) {
    out = KeyInputs{};
    CompileOneOptions options{false, true, false, &out};
    options.dxc = dxc;
    const CompileResult r = compile_one(req, options, nullptr);
    if (!r.ok) { error = r.diagnostics; return false; }
    return true;
}

std::vector<std::uint8_t> key_inputs_file(std::vector<KeyInputs> records) {
    const auto before = [](const KeyInputs& a, const KeyInputs& b) {
        const auto row = [](const KeyInput& i) { return std::tie(i.name, i.value); };
        if (a.request != b.request) return a.request < b.request;
        return a.key != b.key ? a.key < b.key : std::ranges::lexicographical_compare(a.inputs, b.inputs, {}, row, row);
    };
    std::sort(records.begin(), records.end(), before);
    records.erase(std::unique(records.begin(), records.end(), [&before](const KeyInputs& a, const KeyInputs& b) { return !before(a, b); }), records.end());
    core::json::Array entries;
    for (const KeyInputs& k : records) {
        core::json::Array inputs;
        for (const KeyInput& i : k.inputs) inputs.emplace_back(core::json::Object{{"name", core::json::Value(i.name)}, {"value", core::json::Value(i.value)}});
        entries.emplace_back(core::json::Object{{"request", core::json::Value(k.request)}, {"key", core::json::Value(key_hex(k.key))}, {"inputs", core::json::Value(std::move(inputs))}});
    }
    const std::string text = core::json::write(core::json::Value(core::json::Object{{"format", core::json::Value("jage-shader-key-inputs")}, {"version", core::json::Value(std::int64_t{1})},
                                                                                     {"entries", core::json::Value(std::move(entries))}}));
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

bool read_key_inputs_file(std::string_view text, std::vector<KeyInputs>& out) {
    out.clear();
    return parse_key_inputs(text, out);
}

bool key_versions_current(const KeyInputs& entry, std::string& differs) {
    const auto recorded = [&](std::string_view name) -> std::string_view {
        const auto it = std::ranges::find(entry.inputs, name, &KeyInput::name);
        return it == entry.inputs.end() ? std::string_view() : std::string_view(it->value);
    };
    const std::string rules = profile_rules_input(profile_rules(recorded("profile")));
    // a key without a row says something too: it was made before its target's row stood in it
    if (Target target{}; parse_target(recorded("target"), target)) {
        const std::string row = keyed_row(target_info(target));
        const std::string_view was = recorded("target row");
        if (was != row) {
            differs = "target row: " + (was.empty() ? std::string("none") : std::string(was)) + " in the pack, " + (row.empty() ? std::string("none") : row) + " here";
            return false;
        }
    }
    const auto here = [&](std::string_view name) -> std::string_view {
        for (const auto& [input, value] : kKeyStart) if (name == input) return value;
        if (name == "profile rules") return rules;
        if (name == "dxc") return dxc_version();
        if (name == "vulkan") return kVulkanVersion;
        if (name == "metal-via-spirv") return kMetalViaSpirvVersion;
        if (name == "metal-centroid") return kMetalCentroidVersion;
        if (name == "glsl-es") return kGlslEsVersion;
        if (name == "glsl-es-indexed") return kGlslEsIndexedVersion;
        if (name == "wgsl") return kWgslVersion;
        return {};
    };
    for (const KeyInput& k : entry.inputs) {
        std::string_view now = here(k.name);
        // the profile's rules decide which of the two a fragment stage takes
        if (k.name == "metal-fragment") now = k.value == kMetalFragmentNoBaryVersion ? kMetalFragmentNoBaryVersion : kMetalFragmentVersion;
        if (now.empty() || now == k.value) continue;
        differs = k.name + ": " + k.value + " in the pack, " + std::string(now) + " here";
        return false;
    }
    return true;
}

bool RequestLess::operator()(const CompileRequest& a, const CompileRequest& b) const noexcept {
    const auto all = [](const CompileRequest& q) {
        return std::tie(q.source_path, q.entry, q.stage, q.target, q.defines, q.search_paths, q.profile, q.debug_info, q.optimize, q.disabled_warnings, q.metal_quad_guard);
    };
    return all(a) < all(b);
}

std::vector<CompileResult> compile_batch(std::span<const CompileRequest> requests, const BatchGoOn& go_on) {
    std::vector<CompileResult> results;
    if (requests.empty()) return results;
    if (!compiler_available() || requests.size() == 1) {
        results.reserve(requests.size());
        CompileOneOptions options;
        options.checked = true;
        for (const CompileRequest& req : requests) {
            if (go_on && !go_on(results.size())) break;
            results.push_back(compile_one(req, options, nullptr));
        }
        CompileResult left;
        left.left_out = true;
        results.resize(requests.size(), left);
        return results;
    }
    const BatchScope batch_scope;
    struct Group {
        std::size_t first = 0;
        std::vector<std::size_t> duplicates;
        CompileResult result;
        CompileOneMeta meta;
    };
    std::vector<Group> groups;
    std::vector<std::size_t> index_to_group(requests.size(), 0);
    std::map<RequestIdentity, std::size_t> seen;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto [it, inserted] = seen.emplace(RequestIdentity{&requests[i]}, groups.size());
        if (inserted) {
            Group g;
            g.first = i;
            groups.push_back(std::move(g));
            index_to_group[i] = it->second;
        } else {
            groups[it->second].duplicates.push_back(i);
            index_to_group[i] = it->second;
        }
    }
    const unsigned workers = batch_workers(groups.size());
    std::vector<std::size_t> places;
    for (const Group& g : groups) places.push_back(g.first);
    const std::vector<Chunk> chunks = chunks_of(requests, places, workers);
    std::atomic<std::size_t> next{0};
    std::mutex asking;
    std::size_t ended = 0;
    bool goes_on = true;
    const auto more = [&](std::size_t did) {
        if (!go_on) return true;
        const std::lock_guard lock(asking);
        ended += did;
        return goes_on = goes_on && go_on(ended);
    };
    if (go_on) for (Group& g : groups) g.result.left_out = true;
    auto worker_fn = [&] {
        if (!more(0)) return;
        for (std::size_t slot = next.fetch_add(1, std::memory_order_relaxed); slot < chunks.size(); slot = next.fetch_add(1, std::memory_order_relaxed)) {
            StageGroup stages;
            for (const std::size_t at : chunks[slot].places) {
                Group& g = groups[index_to_group[at]];
                CompileOneOptions options{false, true, !g.duplicates.empty()};
                options.checked = true;
                g.result = compile_one(requests[at], options, &g.meta, &stages);
                if (!more(1 + g.duplicates.size())) return;
            }
        }
    };
    if (workers <= 1) {
        worker_fn();
    } else {
        jobs::Counter done;
        for (unsigned w = 0; w < workers; ++w) jobs::run(jobs::JobDesc{"shader-compile", "shaders", worker_fn, &done});
        jobs::wait(done);
    }
    results.resize(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        Group& g = groups[index_to_group[i]];
        if (g.result.left_out) { results[i] = g.result; continue; }
        if (g.meta.undeclared) g_missing_entry_requests.fetch_add(1, std::memory_order_relaxed);
        if (i == g.first) {
            results[i] = g.result;
            for (const std::string& w : g.meta.warnings) core::emit(core::Severity::Warning, "shaders", w);
        } else if (g.meta.undeclared) {
            results[i] = g.result;
            results[i].diagnostics = format_undeclared_entry(requests[i]);
        } else if (g.result.ok) {
            results[i] = g.meta.pre_rule_cached;
            apply_rule(requests[i], g.meta.rules, results[i], false, nullptr);
        } else {
            results[i] = g.result;
            for (const std::string& w : g.meta.warnings) core::emit(core::Severity::Warning, "shaders", w);
        }
        if (g.meta.should_log) {
            CompileRequest rec = requests[i];
            rec.profile = g.meta.recorded.profile;
            log_request(results[i].key, results[i].ok ? "ok" : "failed", rec);
        }
    }
    return results;
}

bool AskedOnce::ask(std::span<const CompileRequest> requests, const BatchGoOn& go_on, const Tell& tell) {
    std::set<RequestIdentity> queued;
    std::vector<CompileRequest> fresh;
    for (const CompileRequest& q : requests) if (!answers_.contains(q) && queued.insert(RequestIdentity{&q}).second) fresh.push_back(q);
    if (fresh.empty() && go_on && !go_on(0)) return false;
    std::vector<CompileResult> made = compile_batch(fresh, go_on);
    bool whole = true;
    for (std::size_t i = 0; i < made.size(); ++i) {
        if (made[i].left_out) { whole = false; continue; }
        made[i].code = std::vector<std::uint8_t>();  // gives the memory back
        answers_.emplace(fresh[i], std::move(made[i]));
    }
    if (tell) for (const CompileRequest& q : requests) {
        const auto answer = answers_.find(q);
        if (answer == answers_.end()) break;
        tell(q, answer->second);
    }
    return whole;
}

void precompile_batch(std::span<const CompileRequest> requests) {
    if (!compiler_available() || requests.empty()) return;
    const std::vector<std::size_t> unique = unique_places(requests);
    const unsigned workers = batch_workers(unique.size());
    if (workers <= 1) return;
    const BatchScope batch_scope;
    const std::vector<Chunk> chunks = chunks_of(requests, unique, workers);
    std::atomic<std::size_t> next{0};
    jobs::Counter done;
    auto worker_fn = [&] {
        for (std::size_t slot = next.fetch_add(1, std::memory_order_relaxed); slot < chunks.size(); slot = next.fetch_add(1, std::memory_order_relaxed)) {
            StageGroup stages;
            for (const std::size_t at : chunks[slot].places) (void)compile_one(requests[at], CompileOneOptions{false, true, true}, nullptr, &stages);
        }
    };
    for (unsigned w = 0; w < workers; ++w) jobs::run(jobs::JobDesc{"shader-precompile", "shaders", worker_fn, &done});
    jobs::wait(done);
}

struct BackgroundBatch::Shared {
    std::vector<CompileRequest> requests;
    std::vector<Chunk> chunks;
    std::size_t total = 0;
    bool checks_later = false;
    std::atomic<std::size_t> next{0}, compiled{0};
    std::atomic<unsigned> running{0};
    std::atomic<bool> stopped{false};
    std::unique_ptr<core::Work> work;
    std::vector<platform::ThreadHandle> threads;
    std::function<void(const CompileRequest&)> then;

    static void run(void* user) {
        Shared& s = *static_cast<Shared*>(user);
        {
            const BatchScope sessions;
            CompileOneOptions options{false, true, true, nullptr, &s.stopped};
            options.check_later = s.checks_later;
            while (!s.stopped.load(std::memory_order_acquire)) {
                const std::size_t slot = s.next.fetch_add(1, std::memory_order_relaxed);
                if (slot >= s.chunks.size()) break;
                StageGroup stages;
                for (const std::size_t at : s.chunks[slot].places) {
                    if (s.stopped.load(std::memory_order_acquire)) break;
                    const CompileRequest& request = s.requests[at];
                    if (compile_one(request, options, nullptr, &stages).ok && s.then) s.then(request);
                    s.work->advance(s.compiled.fetch_add(1, std::memory_order_acq_rel) + 1);
                }
            }
        }
        backend::release_thread();
        // the last thread ends the work after done() turned true: the end wakes the shell, which then asks
        if (s.running.fetch_sub(1, std::memory_order_acq_rel) == 1) s.work.reset();
    }
};

BackgroundBatch::BackgroundBatch(std::vector<CompileRequest> requests, std::string_view title, std::function<void(const CompileRequest&)> then, bool checks_later) : shared_(std::make_unique<Shared>()) {
    Shared& s = *shared_;
    s.then = std::move(then);
    s.checks_later = checks_later;
    if (!compiler_available() || requests.empty()) return;
    s.requests = std::move(requests);
    const std::vector<std::size_t> unique = unique_places(s.requests);
    s.total = unique.size();
    s.work = std::make_unique<core::Work>(title);
    s.work->step({}, 0, s.total);
    const unsigned workers = batch_workers(s.total);
    s.chunks = chunks_of(s.requests, unique, workers);
    s.threads.resize(workers);
    s.running.store(workers, std::memory_order_release);
    for (platform::ThreadHandle& t : s.threads)
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Shared::run, &s, t)) Shared::run(&s);
}

BackgroundBatch::~BackgroundBatch() { stop(); wait(); }
void BackgroundBatch::stop() noexcept { shared_->stopped.store(true, std::memory_order_release); }
void BackgroundBatch::wait() {
    for (platform::ThreadHandle& t : shared_->threads) if (t.joinable) platform::join_thread(t);
    shared_->work.reset();
}
bool BackgroundBatch::done() const noexcept { return shared_->running.load(std::memory_order_acquire) == 0; }
std::size_t BackgroundBatch::total() const noexcept { return shared_->total; }
std::size_t BackgroundBatch::compiled() const noexcept { return shared_->compiled.load(std::memory_order_acquire); }

std::string missing_requests_file() { return platform::join(cache_directory(), "missing.txt"); }

void set_project_root(std::string_view directory) { set_project_resolved_root(directory.empty() ? nullptr : std::make_shared<const platform::ResolvedRoot>(std::string(directory))); }
std::string project_root() { std::lock_guard lock(g_missing_mutex); return project_given(); }
void set_project_resolved_root(std::shared_ptr<const platform::ResolvedRoot> root) { std::lock_guard lock(g_missing_mutex); g_project_root = std::move(root); }
std::shared_ptr<const platform::ResolvedRoot> project_resolved_root() { std::lock_guard lock(g_missing_mutex); return g_project_root; }
void add_path_map(std::string_view recorded_prefix, std::string_view local_directory) {
    std::lock_guard lock(g_missing_mutex);
    if (recorded_prefix.empty() || local_directory.empty()) return;
    g_path_maps.emplace_back(platform::normalize(recorded_prefix), std::make_shared<const platform::ResolvedRoot>(std::string(local_directory)));
}
void clear_path_maps() { std::lock_guard lock(g_missing_mutex); g_path_maps.clear(); }

namespace {
const char* const kRequestFields = "jage-shader-request:1";
// A recorded prefix can belong to a different machine. Compare it before folding its suffix.
std::string_view relative_to(std::string_view path, std::string_view root) {
    if (root.empty() || !path.starts_with(root)) return {};
    if (path == root) return ".";
    if (root.back() == '/') return path.substr(root.size());
    return path[root.size()] == '/' ? path.substr(root.size() + 1) : std::string_view{};
}

std::string portable_path(const std::string& path) {
    const std::string n = platform::normalize(path);
    const auto relative = [&](const std::string& root) -> std::string {
        if (root.empty()) return {};
        if (const auto rel = relative_to(n, platform::normalize(root)); !rel.empty()) return std::string(rel);
        if (platform::is_absolute(n) && platform::is_absolute(root)) return {};
        return std::string(relative_to(platform::absolute_path(n), platform::absolute_path(root)));
    };
    const std::string library = engine_library_path();
    if (const std::string rel = relative(library); !rel.empty()) return "lib:" + rel;
    const std::string dependencies = dependency_library_path();
    if (const std::string rel = relative(dependencies); !rel.empty()) return "dep:" + rel;
    std::string suffix, error;
    if (platform::ResolvedRoot(library).relative_of(n, suffix, error)) return "lib:" + (suffix.empty() ? std::string(".") : suffix);
    if (!dependencies.empty() && platform::ResolvedRoot(dependencies).relative_of(n, suffix, error)) return "dep:" + (suffix.empty() ? std::string(".") : suffix);
    if (const auto project = project_resolved_root()) {
        if (const std::string rel = relative(project->as_given()); !rel.empty()) return "project:" + rel;
        if (const std::string rel = relative(project->resolved()); !rel.empty()) return "project:" + rel;
    }
    return n;
}
std::string local_path(std::string_view portable, platform::FolderItself itself) {
    const auto resolve = [itself](const platform::ResolvedRoot& root, std::string_view relative) -> std::string {
        std::string full, error;
        if (relative.empty() || platform::is_absolute(relative, platform::PathForm::Windows) || !root.inside(relative, full, error, itself)) return {};
        return full;
    };
    if (portable.starts_with("lib:")) return resolve(platform::ResolvedRoot(engine_library_path()), portable.substr(4));
    if (portable.starts_with("dep:")) {
        const std::string dependencies = dependency_library_path();
        return dependencies.empty() ? std::string{} : resolve(platform::ResolvedRoot(dependencies), portable.substr(4));
    }
    if (portable.starts_with("project:")) {
        const auto root = project_resolved_root();
        return root ? resolve(*root, portable.substr(8)) : std::string{};
    }
    std::lock_guard lock(g_missing_mutex);
    for (const auto& [prefix, root] : g_path_maps) {
        const auto rel = relative_to(portable, prefix);
        if (!rel.empty()) return resolve(*root, rel);
    }
    return {};
}
std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (true) {
        const auto j = s.find(sep, i);
        out.push_back(s.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i));
        if (j == std::string_view::npos) break;
        i = j + 1;
    }
    return out;
}
}  // namespace

std::vector<std::string> common_defines() { return effective_defines(CompileRequest{}, Target::Spirv, profile_rules({}), false); }

std::vector<std::string> library_search_paths(std::string_view source_path) {
    const std::string lib = engine_library_path();
    std::vector<std::string> out{platform::join(lib, "rhi"), platform::join(lib, "renderer")};
    const std::string path = platform::normalize(source_path);
    const auto rel = relative_to(path, platform::join(lib, "renderer"));
    if (rel.empty() || rel.find('/') != std::string::npos || !rel.starts_with("fsr3_")) return out;
    if (const std::string dependencies = dependency_library_path(); !dependencies.empty()) {
        out.push_back(platform::join(dependencies, "fidelityfx/upscalers/fsr3/include/gpu"));
        out.push_back(platform::join(dependencies, "fidelityfx/api/internal/gpu"));
    }
    return out;
}

// tab-separated: tag, source, entry, stage, target, profile, debug, optimize, defines (';'), search paths (';'), requesting site, disabled warnings (';')
std::string request_line(const CompileRequest& req) {
    std::string defines, search, warnings;
    for (const std::string& d : req.defines) defines += (defines.empty() ? "" : ";") + d;
    for (const std::string& p : req.search_paths) search += (search.empty() ? "" : ";") + portable_path(p);
    for (const std::string& w : req.disabled_warnings) warnings += (warnings.empty() ? "" : ";") + w;
    std::string line = std::string(kRequestFields) + "\t" + portable_path(req.source_path) + "\t" + req.entry + "\t" + std::string(stage_name(req.stage)) + "\t" + std::string(target_name(req.target)) + "\t" + req.profile + "\t" +
           (req.debug_info ? "1" : "0") + "\t" + (req.optimize ? "1" : "0") + "\t" + defines + "\t" + search + "\t" + req.site + "\t" + warnings;
    if (req.metal_quad_guard == MetalQuadGuard::On) line += "\t1";
    return line;
}

std::string request_without_site(std::string_view line) {
    CompileRequest req;
    if (parse_request_line(line, req)) {
        req.site.clear();
        return request_line(req);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    const auto fields = split(line, '\t');
    if (fields.size() < 11 || fields.size() > 13 || fields.front() != kRequestFields) return std::string(line);
    std::string key(line);
    key.erase(static_cast<std::size_t>(fields[10].data() - line.data()), fields[10].size());
    return key;
}

bool parse_request_line(std::string_view line, CompileRequest& out) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    const std::vector<std::string_view> f = split(line, '\t');
    if (f.size() < 10 || f.size() > 13 || f[0] != kRequestFields) return false;  // older files end before the site (11), warnings (12) or Metal quad guard (13)
    out = CompileRequest{};
    out.source_path = local_path(f[1], platform::FolderItself::Refused);
    out.entry = std::string(f[2]);
    bool stage = false, target = false;
    for (int k = 0; k < 5; ++k) if (f[3] == kStageNames[k]) { out.stage = static_cast<Stage>(k); stage = true; }
    target = parse_target(f[4], out.target);
    out.profile = std::string(f[5]);
    out.debug_info = f[6] == "1";
    out.optimize = f[7] == "1";
    if (!f[8].empty()) for (const std::string_view d : split(f[8], ';')) out.defines.emplace_back(d);
    if (!f[9].empty()) {
        for (const std::string_view p : split(f[9], ';')) {
            std::string local = local_path(p, platform::FolderItself::Allowed);
            if (local.empty()) return false;
            out.search_paths.push_back(std::move(local));
        }
    }
    if (f.size() >= 11) out.site = std::string(f[10]);
    if (f.size() >= 12 && !f[11].empty()) for (const std::string_view w : split(f[11], ';')) out.disabled_warnings.emplace_back(w);
    if (f.size() == 13 && f[12] == "1") out.metal_quad_guard = MetalQuadGuard::On;
    return stage && target && !out.source_path.empty();
}

namespace {

std::string target_list() {
    std::string list;
    for (const TargetInfo& info : targets()) { if (!list.empty()) list += ", "; list += info.name; }
    return list;
}
#if JAGE_SHADER_COMPILER
constexpr const char* kStageList = "vertex, fragment, compute, task or mesh";
bool parse_stage(std::string_view name, Stage& out) {
    for (int k = 0; k < 5; ++k) if (name == kStageNames[k]) { out = static_cast<Stage>(k); return true; }
    return false;
}
#endif

// A DXIL stage's local arrays in indexable storage as ", 2 indexable arrays [8 x float] [8 x float]"; empty for other targets and none.
std::string indexable_note(Target target, std::span<const std::uint8_t> code) {
    if (target != Target::Dxil) return {};
    std::vector<std::string> arrays;
    std::string error;
    if (!dxil_indexable_arrays(code, arrays, error)) return ", indexable arrays unread: " + error;
    if (arrays.empty()) return {};
    std::string note = ", " + std::to_string(arrays.size()) + " indexable arrays";
    for (const std::string& t : arrays) note += " " + t;
    return note;
}

std::string format_byte_size(std::uint64_t bytes) {
    char buf[64];
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= (std::uint64_t{1} << 30)) std::snprintf(buf, sizeof buf, "%.2f GiB", static_cast<double>(bytes) / kGiB);
    else if (bytes >= (std::uint64_t{1} << 20)) std::snprintf(buf, sizeof buf, "%.2f MiB", static_cast<double>(bytes) / kMiB);
    else if (bytes >= (std::uint64_t{1} << 10)) std::snprintf(buf, sizeof buf, "%.2f KiB", static_cast<double>(bytes) / kKiB);
    else std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(bytes));
    return buf;
}

// The set an engine package brings, from the cache folders of runs of the template games, and the check that such a run finds all of its shaders in one.
int cmd_shader_set(std::span<const std::string_view> args) {
    std::string out, check;
    std::vector<std::string> caches;
    bool usage = args.empty();
    for (std::size_t i = 0; i < args.size() && !usage; ++i) {
        const std::string_view a = args[i];
        const bool value = i + 1 < args.size() && !args[i + 1].starts_with("--");
        if (a == "--check") check = value ? std::string(args[++i]) : shipped_directory();
        else if (!value) usage = true;
        else if (a == "--out") out = args[++i];
        else if (a == "--cache") caches.emplace_back(args[++i]);
        else usage = true;
    }
    if (usage || out.empty() == check.empty() || caches.empty()) {
        std::printf("usage: jage shader-set (--out <dir> | --check [<dir>]) --cache <dir>...\n");
        return 2;
    }
    std::set<std::string> names;
    MadePipelines made, held_made;  // the pipelines of the builds among the runs, and the folder's
    std::string why;
    std::uint64_t total = 0;
    std::size_t absent = 0;
    for (const std::string& dir : caches) {
        if (const std::string file = platform::join(dir, std::string(kMadePipelinesFile)); platform::exists(file) && !read_made_pipelines(file, made, &why)) {
            std::printf("shader-set: %s is not used: %s\n", file.c_str(), why.c_str());
            return 1;
        }
        std::vector<platform::FileInfo> listing;
        if (!platform::list_directory(dir, listing)) { std::printf("shader-set: cannot read %s\n", dir.c_str()); return 1; }
        for (const platform::FileInfo& f : listing) {
            if (f.directory || f.link || !is_cache_blob_name(f.name) || !names.insert(f.name).second) continue;
            const std::string file = platform::join(dir, f.name);
            CompileResult r;
            const Entry entry = cache_read(file, r);
            if (entry == Entry::None) { std::printf("shader-set: %s is no whole compiled shader\n", file.c_str()); return 1; }
            if (entry == Entry::Failed) continue;
            total += f.size;
            if (!check.empty()) {
                CompileResult held;
                if (cache_read(platform::join(check, f.name), held) == Entry::Compiled) continue;
                std::printf("shader-set: %s holds no %s\n", check.c_str(), f.name.c_str());
                ++absent;
            } else if (std::vector<std::uint8_t> bytes; !platform::create_directories(out) || !platform::read_file(file, bytes) || !platform::write_file(platform::join(out, f.name), bytes)) {
                std::printf("shader-set: cannot write %s\n", platform::join(out, f.name).c_str());
                return 1;
            }
        }
    }
    if (names.empty()) { std::printf("shader-set: the cache folders hold no compiled shader\n"); return 1; }
    const std::string made_file = platform::join(check.empty() ? out : check, std::string(kMadePipelinesFile));
    if (check.empty() && !made.hashes.empty() && !write_made_pipelines(made_file, made)) { std::printf("shader-set: cannot write %s\n", made_file.c_str()); return 1; }
    if (!check.empty() && !made.hashes.empty()) {
        held_made.backend = made.backend;
        if (!read_made_pipelines(made_file, held_made, &why)) { std::printf("shader-set: %s is not used: %s\n", made_file.c_str(), why.c_str()); return 1; }
        const std::size_t missing = static_cast<std::size_t>(std::count_if(made.hashes.begin(), made.hashes.end(), [&](std::uint64_t hash) { return !held_made.hashes.contains(hash); }));
        if (missing != 0) std::printf("shader-set: %s lacks %zu of the %zu graphics pipelines the runs made\n", made_file.c_str(), missing, made.hashes.size());
        absent += missing;
    }
    if (absent != 0) return 1;
    std::printf("%zu compiled shaders, %s, and %zu graphics pipelines %s %s\n", names.size(), format_byte_size(total).c_str(), made.hashes.size(), check.empty() ? "written to" : "all in", (check.empty() ? out : check).c_str());
    return 0;
}

// What answered a command's compile, after its size.
const char* answered_by(const CompileResult& r) { return r.from_shared ? " (shared cache)" : r.from_cache ? " (cache)" : ""; }

// One line on the shared cache under a command that compiles; nothing where no store was asked.
void print_shared_stats() {
    const SharedStats s = shared_stats();
    if (s.hits + s.misses + s.refused == 0) return;
    std::printf("shared cache: %llu taken, %llu not there, %llu damaged, %llu stored\n", static_cast<unsigned long long>(s.hits), static_cast<unsigned long long>(s.misses), static_cast<unsigned long long>(s.refused), static_cast<unsigned long long>(s.stored));
}

int cmd_shader_cache(std::span<const std::string_view> args) {
    std::string cache;
    bool trim = false, json_out = false, has_max_size = false;
    std::uint64_t max_size = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        auto next = [&]() -> std::string_view { return i + 1 < args.size() ? args[++i] : std::string_view{}; };
        if (a == "--cache") {
            cache = std::string(next());
            if (cache.empty()) { std::printf("--cache takes a directory\n"); return 2; }
        } else if (a == "--trim") {
            trim = true;
        } else if (a == "--max-size") {
            const std::string_view val = next();
            if (!parse_cache_size(val, max_size)) { std::printf("--max-size takes bytes or a number with K, M, G or T\n"); return 2; }
            has_max_size = true;
        } else if (a == "--json") {
            json_out = true;
        } else {
            std::printf("usage: jage shader-cache [--cache <dir>] [--trim] [--max-size <size>] [--json]\n");
            return 2;
        }
    }
    if (has_max_size && !trim) { std::printf("--max-size requires --trim\n"); return 2; }
    CacheStats s;
    if (trim) {
        const std::uint64_t limit = has_max_size ? max_size : cache_max_bytes();
        s = (has_max_size || limit != 0) ? trim_cache(limit, cache) : cache_stats(cache);
    } else {
        s = cache_stats(cache);
    }
    if (!s.ok) {
        if (json_out) {
            core::json::Object o;
            o.emplace_back("error", core::json::Value(s.error));
            o.emplace_back("directory", core::json::Value(s.directory));
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            std::printf("shader-cache: %s\n", s.error.c_str());
        }
        return 1;
    }
    if (json_out) {
        core::json::Object o;
        o.emplace_back("directory", core::json::Value(s.directory));
        o.emplace_back("entries", core::json::Value(static_cast<std::int64_t>(s.entries)));
        o.emplace_back("bytes", core::json::Value(static_cast<std::int64_t>(s.bytes)));
        o.emplace_back("max_bytes", core::json::Value(static_cast<std::int64_t>(s.max_bytes)));
        o.emplace_back("removed_entries", core::json::Value(static_cast<std::int64_t>(s.removed_entries)));
        o.emplace_back("removed_bytes", core::json::Value(static_cast<std::int64_t>(s.removed_bytes)));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        return 0;
    }
    std::printf("shader cache: %s\n", s.directory.c_str());
    std::printf("entries: %llu\n", static_cast<unsigned long long>(s.entries));
    std::printf("bytes: %llu (%s)\n", static_cast<unsigned long long>(s.bytes), format_byte_size(s.bytes).c_str());
    if (s.max_bytes == 0) std::printf("limit: unbounded\n");
    else std::printf("limit: %llu (%s)\n", static_cast<unsigned long long>(s.max_bytes), format_byte_size(s.max_bytes).c_str());
    if (trim) std::printf("removed: %llu entries, %llu bytes (%s)\n", static_cast<unsigned long long>(s.removed_entries), static_cast<unsigned long long>(s.removed_bytes), format_byte_size(s.removed_bytes).c_str());
    return 0;
}

// Lists every entry point of the engine library as request lines, or compiles them all for one target through the cache.
int cmd_shader_library(std::span<const std::string_view> args) {
    Target target = Target::Spirv;
    std::string profile, cache;
    bool build = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto a = args[i];
        auto next = [&]() -> std::string_view { return i + 1 < args.size() ? args[++i] : std::string_view{}; };
        if (a == "--target") { const auto t = next(); if (!parse_target(t, target)) { std::printf("unknown target '%.*s': %s\n", static_cast<int>(t.size()), t.data(), target_list().c_str()); return 2; } }
        else if (a == "--profile") profile = std::string(next());
        else if (a == "--cache") cache = std::string(next());
        else if (a == "--build") build = true;
        else { std::printf("usage: jage shader-library [--target <target>] [--profile <name>] [--build] [--cache <dir>]\n"); return 2; }
    }
    const std::vector<CompileRequest> requests = library_requests(target, profile);
    if (requests.empty()) { std::printf("no entry point found in the engine library %s\n", engine_library_path().c_str()); return 1; }
    if (!build) {
        for (const CompileRequest& req : requests) std::printf("%s\n", request_line(req).c_str());
        return 0;
    }
    if (!compiler_available()) { std::printf("this program carries no shader compiler: shader-library --build runs on a host build with Slang\n"); return 1; }
    if (!cache.empty()) set_cache_directory(cache);
    int failed = 0, cached = 0;
    std::uint64_t bytes = 0;
    const std::int64_t start = platform::monotonic_ns();
    std::vector<CompileResult> results;
    {
        const jobs::ScopedStart own_jobs;
        results = compile_batch(requests);
    }
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const CompileRequest& req = requests[i];
        const CompileResult& r = results[i];
        const std::string file = portable_path(req.source_path);
        if (!r.ok) { std::printf("  FAIL %s %s: %s\n", file.c_str(), req.entry.c_str(), r.diagnostics.c_str()); ++failed; continue; }
        std::printf("  %s %s %s %s %zu bytes%s%s\n", key_hex(r.key).c_str(), file.c_str(), req.entry.c_str(), std::string(stage_name(req.stage)).c_str(), r.code.size(), answered_by(r), indexable_note(target, r.code).c_str());
        bytes += r.code.size();
        if (r.from_cache) ++cached;
    }
    const double seconds = static_cast<double>(platform::monotonic_ns() - start) / 1e9;
    std::printf("%zu entry points for %s, %d failed, %d from the cache, %llu bytes of code, %.1f s, cache %s\n", requests.size(), std::string(target_name(target)).c_str(), failed, cached, static_cast<unsigned long long>(bytes), seconds, cache_directory().c_str());
    print_shared_stats();
    return failed == 0 ? 0 : 1;
}

#if JAGE_SHADER_COMPILER
int cmd_shader_compile(std::span<const std::string_view> args) {
    const ProjectRootScope keep;
    CompileRequest req;
    std::string out, platform_dir;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto a = args[i];
        auto next = [&]() -> std::string_view { return i + 1 < args.size() ? args[++i] : std::string_view{}; };
        if (a == "--entry") req.entry = std::string(next());
        else if (a == "--out") out = std::string(next());
        else if (a == "--define") req.defines.emplace_back(next());
        else if (a == "--disable-warning") req.disabled_warnings.emplace_back(next());  // generated shader graphs: 30081 and 15205
        else if (a == "--include") req.search_paths.emplace_back(next());
        else if (a == "--profile") req.profile = std::string(next());
        else if (a == "--platform-library") platform_dir = std::string(next());
        else if (a == "--project") set_project_root(next());
        else if (a == "--debug") req.debug_info = true;
        else if (a == "--no-opt") req.optimize = false;
        else if (a == "--stage") { const auto s = next(); if (!parse_stage(s, req.stage)) { std::printf("unknown stage '%.*s': %s\n", static_cast<int>(s.size()), s.data(), kStageList); return 2; } }
        else if (a == "--target") { const auto t = next(); if (!parse_target(t, req.target)) { std::printf("unknown target '%.*s': %s\n", static_cast<int>(t.size()), t.data(), target_list().c_str()); return 2; } }
        else if (!a.empty() && a.front() != '-') req.source_path = std::string(a);
    }
    if (req.source_path.empty()) { std::printf("usage: jage shader-compile <file.slang> --entry <name> --stage <stage> --target <target> [--profile <name>] [--platform-library <dir>] [--out <file>] [--include <dir>] [--project <dir>] [--define N=V] [--disable-warning <number>] [--debug] [--no-opt]\n"); return 2; }
    req.search_paths.push_back(folder_of(req.source_path));  // the file named on the command line is a source the caller chose
    if (!platform_dir.empty()) set_platform_library(req.profile.empty() ? default_profile() : req.profile, platform_dir);
    const CompileResult r = std::move(compile_batch({&req, 1}).front());
    if (!r.diagnostics.empty()) std::fprintf(stderr, "%s\n", r.diagnostics.c_str());
    if (!r.ok) return 1;
    std::printf("%s %s %s: %zu bytes%s, %zu bindings, %zu inputs, %zu non-uniform resource indices%s\n", req.source_path.c_str(), req.entry.c_str(), target_name(req.target).data(), r.code.size(), answered_by(r), r.bindings.size(), r.inputs.size(), r.non_uniform.size(), indexable_note(req.target, r.code).c_str());
    for (const Binding& b : r.bindings) std::printf("  binding %s set %u slot %u kind %d size %u\n", b.name.c_str(), b.set, b.slot, static_cast<int>(b.kind), b.size);
    if (!out.empty() && !platform::write_file(out, r.code)) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
    return 0;
}
#endif

// Compiles every request line of a device's missing.txt into the cache (host half of a cache-only build).
int cmd_shader_precompile(std::span<const std::string_view> args) {
    const ProjectRootScope keep;
    struct KeepPathMaps {
        decltype(g_path_maps) previous;
        KeepPathMaps() { std::lock_guard lock(g_missing_mutex); previous = g_path_maps; }
        ~KeepPathMaps() { std::lock_guard lock(g_missing_mutex); g_path_maps = std::move(previous); }
    } keep_maps;
    std::string file, cache;
    std::vector<std::pair<std::string, std::string>> libraries;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--cache" && i + 1 < args.size()) cache = std::string(args[++i]);
        else if (args[i] == "--project" && i + 1 < args.size()) set_project_root(args[++i]);
        else if (args[i] == "--map" && i + 1 < args.size()) {
            const std::string_view v = args[++i];
            const auto eq = v.find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 == v.size()) { std::printf("--map takes <recorded prefix>=<host directory>\n"); return 2; }
            add_path_map(v.substr(0, eq), v.substr(eq + 1));
        }
        else if (args[i] == "--platform-library" && i + 1 < args.size()) {
            const std::string_view v = args[++i];
            const auto eq = v.find('=');
            if (eq == std::string_view::npos) { std::printf("--platform-library takes <profile>=<dir>\n"); return 2; }
            libraries.emplace_back(std::string(v.substr(0, eq)), std::string(v.substr(eq + 1)));
        } else if (!args[i].empty() && args[i].front() != '-') file = std::string(args[i]);
    }
    if (file.empty()) { std::printf("usage: jage shader-precompile <requests.txt> [--cache <dir>] [--platform-library <profile>=<dir>]... [--project <dir>] [--map <recorded prefix>=<host dir>]...\n"); return 2; }
    if (!compiler_available()) { std::printf("this program carries no shader compiler: shader-precompile runs on a host build with Slang\n"); return 1; }
    std::string text;
    if (!platform::read_text(file, text)) { std::printf("cannot read %s\n", file.c_str()); return 1; }
    if (!cache.empty()) set_cache_directory(cache);
    for (const auto& [profile, dir] : libraries) set_platform_library(profile, dir);
    struct LineItem {
        bool parsed = false;
        std::string raw;
        std::size_t req_index = 0;
    };
    std::vector<LineItem> items;
    std::vector<CompileRequest> requests;
    for (const std::string_view line : split(text, '\n')) {
        if (line.empty() || line == "\r") continue;
        CompileRequest req;
        if (!parse_request_line(line, req)) {
            items.push_back(LineItem{false, std::string(line), 0});
            continue;
        }
        items.push_back(LineItem{true, {}, requests.size()});
        requests.push_back(std::move(req));
    }
    std::vector<CompileResult> results;
    if (!requests.empty()) {
        const jobs::ScopedStart own_jobs;
        results = compile_batch(requests);
    }
    int failed = 0, compiled = 0;
    for (const LineItem& item : items) {
        if (!item.parsed) { std::printf("  FAIL unreadable request: %s\n", item.raw.c_str()); ++failed; continue; }
        const CompileRequest& req = requests[item.req_index];
        const CompileResult& r = results[item.req_index];
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(r.key));
        if (!r.ok) { std::printf("  FAIL %s %s: %s\n", req.source_path.c_str(), req.entry.c_str(), r.diagnostics.c_str()); ++failed; continue; }
        std::printf("  %s %s %s %s%s\n", hex, std::string(platform::file_name(req.source_path)).c_str(), req.entry.c_str(), std::string(target_name(req.target)).c_str(), answered_by(r));
        ++compiled;
    }
    std::printf("%d compiled into %s, %d failed\n", compiled, cache_directory().c_str(), failed);
    print_shared_stats();
    return failed == 0 ? 0 : 1;
}

// The request line a cache-only build records reads back as the same request.
bool probe_request_lines() {
    CompileRequest req;
    req.source_path = platform::join(platform::join(engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(platform::join(engine_library_path(), "rhi"));
    req.entry = "vsMain";
    req.stage = Stage::Vertex;
    req.target = Target::Glsl;
    req.profile = "low";
    req.defines = {"A=1"};
    req.disabled_warnings = {"30081", "15205"};
    const std::string line = request_line(req);
    CompileRequest back, older;
    // a line of an older build ends before the warnings and reads as the request without them
    const bool reads_older = parse_request_line(std::string_view(line).substr(0, line.rfind('\t')), older) && older.disabled_warnings.empty() && older.entry == req.entry;
    return reads_older && line.find("lib:rhi/flat.slang") != std::string::npos && parse_request_line(line, back) && platform::normalize(back.source_path) == platform::normalize(req.source_path) &&
           back.entry == req.entry && back.stage == req.stage && back.target == req.target && back.profile == req.profile && back.defines == req.defines && back.disabled_warnings == req.disabled_warnings;
}

#if JAGE_SHADER_COMPILER
bool probe_library_compiles() {
    const std::string lib = engine_library_path();
    const std::string src = platform::join(lib, "probe.slang");
    if (!platform::exists(src)) return false;
    for (const Target t : {Target::Spirv, Target::Metal, Target::MetalViaSpirv}) {
        CompileRequest req;
        req.source_path = src;
        req.entry = "vsMain";
        req.stage = Stage::Vertex;
        req.target = t;
        const CompileResult r = compile(req);
        if (!r.ok || r.code.empty()) return false;
    }
    return true;
}

// The low profile holds for the forward shader: constant-buffer table, no non-uniform resource index.
bool probe_low_profile_clean() {
    const std::string lib = engine_library_path();
    const std::string src = platform::join(platform::join(lib, "renderer"), "lit.slang");
    if (!platform::exists(src)) return false;
    for (const auto& [entry, stage] : {std::pair{"vsMain", Stage::Vertex}, std::pair{"fsMain", Stage::Fragment}}) {
        CompileRequest req;
        req.source_path = src;
        req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
        req.entry = entry;
        req.stage = stage;
        req.target = Target::Spirv;
        req.profile = "low";
        const CompileResult r = compile(req);
        if (!r.ok || !r.non_uniform.empty()) return false;
        bool windowed = false;
        for (const Binding& b : r.bindings) if (b.name == "gTextures" && b.kind == BindingKind::ConstantBuffer && b.size == kBindlessWindowHandles * 8) windowed = true;
        if (!windowed) return false;
    }
    return true;
}
#endif

}  // namespace
namespace {
constexpr std::string_view kStageMagic = "SFSPLSH1";
void put32(std::vector<std::uint8_t>& o, std::uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
bool get32(std::span<const std::uint8_t> b, std::size_t& at, std::uint32_t& v) {
    if (b.size() < at + 4) return false;
    v = static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24;
    at += 4;
    return true;
}
}  // namespace

std::vector<std::uint8_t> stage_entry(const CompileResult& r) {
    std::vector<std::uint8_t> o(kStageMagic.begin(), kStageMagic.end());
    put32(o, static_cast<std::uint32_t>(r.key));
    put32(o, static_cast<std::uint32_t>(r.key >> 32));
    put32(o, static_cast<std::uint32_t>(r.bindings.size()));
    for (const Binding& b : r.bindings) {
        put32(o, static_cast<std::uint32_t>(b.kind));
        put32(o, b.set);
        put32(o, b.slot);
        put32(o, b.count);
        put32(o, b.size);
        put32(o, b.writable ? 1u : 0u);
        put32(o, static_cast<std::uint32_t>(b.name.size()));
        o.insert(o.end(), b.name.begin(), b.name.end());
    }
    put32(o, static_cast<std::uint32_t>(r.code.size()));
    o.insert(o.end(), r.code.begin(), r.code.end());
    return o;
}
bool read_stage_entry(std::span<const std::uint8_t> b, CompileResult& r) {
    if (b.size() < kStageMagic.size() || std::memcmp(b.data(), kStageMagic.data(), kStageMagic.size()) != 0) return false;
    std::size_t at = kStageMagic.size();
    std::uint32_t lo = 0, hi = 0, count = 0, size = 0;
    if (!get32(b, at, lo) || !get32(b, at, hi) || !get32(b, at, count) || count > 64) return false;
    r = CompileResult{};
    r.key = static_cast<std::uint64_t>(lo) | static_cast<std::uint64_t>(hi) << 32;
    for (std::uint32_t i = 0; i < count; ++i) {
        Binding bind;
        std::uint32_t kind = 0, writable = 0, name = 0;
        if (!get32(b, at, kind) || !get32(b, at, bind.set) || !get32(b, at, bind.slot) || !get32(b, at, bind.count) || !get32(b, at, bind.size) || !get32(b, at, writable) || !get32(b, at, name)) return false;
        if (kind > static_cast<std::uint32_t>(BindingKind::Unknown) || b.size() < at + name) return false;
        bind.kind = static_cast<BindingKind>(kind);
        bind.writable = writable != 0;
        bind.name.assign(reinterpret_cast<const char*>(b.data() + at), name);
        at += name;
        r.bindings.push_back(std::move(bind));
    }
    if (!get32(b, at, size) || b.size() != at + size || size == 0) return false;
    r.code.assign(b.begin() + static_cast<std::ptrdiff_t>(at), b.end());
    r.ok = r.from_cache = true;
    return true;
}

}  // namespace jage::shaders

#if JAGE_SHADER_COMPILER
JAGE_TEST_SCENE_PROBE("low-profile-clean", "shaders", &jage::shaders::probe_low_profile_clean);
JAGE_TEST_SCENE_PROBE("library-compiles", "shaders", &jage::shaders::probe_library_compiles);
#endif
JAGE_TEST_SCENE_PROBE("request-lines", "shaders", &jage::shaders::probe_request_lines);
JAGE_COMMAND("shader-precompile", "shaders", "compile the requests a cache-only build recorded (missing.txt) into the derivation cache", "<requests.txt> [--cache <dir>] [--platform-library <profile>=<dir>] [--project <dir>] [--map <recorded prefix>=<host dir>]", &jage::shaders::cmd_shader_precompile, None,
             {.paths = "cache platform-library project map"});
JAGE_COMMAND("shader-library", "shaders", "list every entry point of the engine shader library as request lines, or compile them all for one target (spirv: SPIR-V 1.3 for Vulkan, each module validated)", "[--target <target>] [--profile <name>] [--build] [--cache <dir>]", &jage::shaders::cmd_shader_library, None,
             {.values = "target profile", .paths = "cache", .flags = "build"});
#if JAGE_SHADER_COMPILER
JAGE_COMMAND("shader-compile", "shaders", "compile a Slang shader through the derivation cache", "<file.slang> --entry <name> --stage <stage> --target <target> [--profile <name>] [--platform-library <dir>] [--out <file>] [--include <dir>] [--project <dir>] [--define N=V] [--disable-warning <number>] [--debug] [--no-opt]", &jage::shaders::cmd_shader_compile, None,
             {.values = "entry stage target profile define disable-warning",
              .paths = "platform-library out include project",
              .flags = "debug no-opt",
              .first = 1});
#endif
JAGE_COMMAND("shader-set", "shaders", "write the compiled shaders an engine package brings from the cache folders of template runs, or check that such a run finds all of its shaders in a set, this engine's own without a folder", "(--out <dir> | --check [<dir>]) --cache <dir>...", &jage::shaders::cmd_shader_set, None,
             {.paths = "out cache", .flags = "check"});
JAGE_COMMAND("shader-cache", "shaders", "report the size of the shader derivation cache, or trim it to a byte limit by least recent use", "[--cache <dir>] [--trim] [--max-size <size>] [--json]", &jage::shaders::cmd_shader_cache, None,
             {.values = "max-size", .paths = "cache", .flags = "trim json"});
