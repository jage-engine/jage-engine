// jage build: items, packs, runtime and code files, the signed manifest; and the mounted content of a built game (manual 28).
#include "jage/build/build.hpp"
#include "exporters/windows_runtime.hpp"
#include "project_revision.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/audio.hpp"
#include "jage/animation/clip.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <atomic>
#include <cstdio>
#include <map>
#include <limits>
#include <mutex>
#include <optional>
#include <set>

#include "json_members.hpp"
#include "layout_paths.hpp"
#include "bake_steps.hpp"
#include "package_steps.hpp"
#include "notices.hpp"
#include "runtime_files.hpp"
#include "video_encode.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/schema/schema.hpp"
#include "jage/build/android.hpp"
#include "jage/build/app.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/release_key.hpp"
#include "glyph_stage.hpp"
#include "parked_files.hpp"
#include "program_identity.hpp"
#include "sprite_stage.hpp"
#include "start_reads.hpp"
#include "load_blocks.hpp"
#include "load_heads.hpp"
#include "jage/renderer/group_heads.hpp"
#include "material_variants.hpp"
#include "textures_by_path.hpp"
#include "shader_census.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/tools.hpp"
#include "jage/csg/csg.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/packages.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/source_stamp.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/memory.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/validation.hpp"
#include "jage/splash/splash.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/parallel.hpp"
#if defined(JAGE_BUILD_TERRAIN)
#include "jage/terrain/render.hpp"
#endif
#include "jage/streaming/package.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kBuildKeys[] = {"bake_steps", "bake_timeouts", "loose", "keep_assets", "textures_by_path", "recorded_loads", "include_shaders", "fonts.languages", "fonts.emoji", "fonts.players_type_text", "max_pipelines_per_tier", "max_variants_per_material", "shader_census.frames", "shader_census.tiers",
                                           "shader_census.runs", "shader_census.skip_scenes", "shader_census.scripted_only", "shader_census.keywords", "shader_census.flipped_materials"};
JAGE_SETTINGS_SECTION("build", kBuildKeys);

// Wall time of the stages of one build, appended to BuildResult::stages as each ends.
class StageClock {
public:
    explicit StageClock(BuildResult* r, const std::function<void(std::string_view, double)>* ended = nullptr) : result_(r), ended_(ended), at_(std::chrono::steady_clock::now()) {}
    void end(const char* name) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - at_).count();
        if (result_ != nullptr) result_->stages.push_back(BuildStage{name, seconds});
        if (ended_ != nullptr && *ended_) (*ended_)(name, seconds);
        at_ = now;
    }
    // after an exporter recorded its own stages: the next stage starts here
    void restart() { at_ = std::chrono::steady_clock::now(); }

private:
    BuildResult* result_;
    const std::function<void(std::string_view, double)>* ended_;
    std::chrono::steady_clock::time_point at_;
};

// The project's roots: a file whose path leaves them through a link or `..` never ships (manual 28, "Content inside the project").
class ProjectBounds {
public:
    explicit ProjectBounds(const scene::Project& project) : project_(project.resolved_root()), cache_(project.cache_root()) {}
    // false, and the path named, when `relative` leaves the project (a file of cache/ is checked below the cache folder, which may be a link)
    bool keeps(std::string_view relative) {
        std::string full;
        return keeps(relative, full);
    }
    // keeps() with the checked full path of `relative`
    bool keeps(std::string_view relative, std::string& full) {
        std::string error;
        const bool cache = relative.starts_with("cache/") && cache_ != nullptr;
        if (cache ? cache_->inside(relative.substr(6), full, error) : project_ != nullptr && project_->inside(relative, full, error)) return true;
        if (std::find(left_.begin(), left_.end(), relative) == left_.end()) left_.emplace_back(relative);
        return false;
    }
    bool link_leaves(const std::string& path, std::string_view relative) { return platform::is_link(path) && !keeps(relative); }
    // the error that names every path that left, empty when none did
    [[nodiscard]] std::string error() const {
        if (left_.empty()) return {};
        std::string list;
        for (std::size_t i = 0; i < left_.size() && i < 8; ++i) list += (i == 0 ? "" : ", ") + left_[i];
        if (left_.size() > 8) list += " and " + std::to_string(left_.size() - 8) + " more";
        return list + (left_.size() == 1 ? " leads" : " lead") + " outside the project through a link or '..': only files inside the project ship, copy them in";
    }

private:
    std::shared_ptr<const platform::ResolvedRoot> project_, cache_;
    std::vector<std::string> left_;
};

// `bounds` (with `under`, the listed folder below the project): a link that leaves the project is named there and not followed. Of a folder that is not there, none.
[[nodiscard]] bool list_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error, ProjectBounds* bounds = nullptr, std::string_view under = {}) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : entries) {
        if (f.name.empty() || f.name[0] == '.') continue;
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (bounds != nullptr && bounds->link_leaves(platform::join(dir, f.name), under.empty() ? r : std::string(under) + "/" + r)) continue;
        if (!f.directory) out.push_back(r);
        else if (!list_files(platform::join(dir, f.name), r, out, error, bounds, under)) return false;
    }
    return true;
}

// First mismatched shader or dependency path relative to the runtime; false with `error` when its files cannot be listed.
bool differing_library_file(const std::string& runtime_dir, std::string& differs, std::string& error) {
    const std::pair<const char*, std::string> folders[] = {{"shaders", shaders::engine_library_path()}, {"shader-dependencies", shaders::dependency_library_path()}};
    for (const auto& [name, ours] : folders) {
        const std::string theirs = platform::join(runtime_dir, name);
        if (ours.empty() || !platform::is_directory(theirs)) continue;
        std::vector<std::string> files;
        if (!list_files(theirs, {}, files, error)) return false;
        std::vector<std::uint8_t> a, b;
        for (const std::string& f : files)
            if (platform::read_file(platform::join(ours, f), b) && (!platform::read_file(platform::join(theirs, f), a) || a != b)) { differs = std::string(name) + "/" + f; return true; }
    }
    return true;
}

// The engine modules a runtime.json lists for a side's player; one without the list holds none. `absent` takes those of the other side alone, which no player of this side needs.
std::vector<assets::EngineModule> runtime_modules(const Value& runtime, bool server, std::vector<std::string>& absent) {
    std::vector<assets::EngineModule> out;
    if (const Value* list = runtime.find("modules"); list != nullptr && list->type() == Type::Array)
        for (const Value& m : list->as_array()) {
            const Value* side = m.find(server ? "server" : "client");
            if (side != nullptr && side->type() == Type::Bool && !side->as_bool()) absent.push_back(detail::string_or_empty(m, "name"));
            else out.push_back({detail::string_or_empty(m, "name"), detail::string_or_empty(m, "version"), detail::string_or_empty(m, "commit")});
        }
    return out;
}

// An executable, a library or an archive of one by its first bytes: PE, ELF, Mach-O, a static archive, WebAssembly.
bool is_native_image(std::span<const std::uint8_t> bytes) {
    const auto starts = [&](std::initializer_list<std::uint8_t> magic) { return bytes.size() >= magic.size() && std::equal(magic.begin(), magic.end(), bytes.begin()); };
    return starts({'M', 'Z'}) || starts({0x7F, 'E', 'L', 'F'}) || starts({0xCF, 0xFA, 0xED, 0xFE}) || starts({0xCA, 0xFE, 0xBA, 0xBE}) || starts({'!', '<', 'a', 'r', 'c', 'h', '>'}) ||
           starts({0, 'a', 's', 'm'});
}

// The server-only libraries whose mark (cmake/JageModules.cmake) stands in a file's bytes, as "<module>/<library>".
void server_only_marks(std::span<const std::uint8_t> bytes, std::vector<std::string>& names) {
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    constexpr std::string_view mark = "JAGE-SERVER-ONLY:";
    for (std::size_t at = text.find(mark); at != text.npos; at = text.find(mark, at + mark.size())) {
        const std::string_view rest = text.substr(at + mark.size(), 256);
        const std::size_t end = rest.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.+-/");
        // the bare word is this check's own text
        if (end == rest.npos || end == 0 || rest[end] != ';') continue;
        if (std::string name(rest.substr(0, end)); std::ranges::find(names, name) == names.end()) names.push_back(std::move(name));
    }
}
// "<version>+<commit>" as a runtime.json records them, the form core::version_string() has
std::string runtime_engine_name(const Value& rt) {
    const std::string version = detail::string_or_empty(rt, "version"), commit = detail::string_or_empty(rt, "commit");
    return (version.empty() ? std::string("unversioned") : version) + "+" + (commit.empty() ? std::string("no commit") : commit);
}

// What a build takes from a runtime folder.
struct RuntimeSide { bool server = false, framework = false, il = false, engine_fonts = false; };

// The files of `rt` for that side, each from the server's or the Jage.Framework player's folder where that has its own, never one of the other side; `symbols`: the debug files, which no build ships.
bool runtime_sources(const ExportRuntime& rt, std::string_view platform, const RuntimeSide& side, std::vector<std::pair<std::string, std::string>>& files, std::vector<std::string>& symbols, std::string& error) {
    std::vector<std::string> own_files;
    if (!list_files(rt.dir, "", own_files, error)) return false;
    std::vector<std::pair<std::string, std::string>> all;
    for (std::string& f : own_files) { std::string at = platform::join(rt.dir, f); all.emplace_back(std::move(f), std::move(at)); }
    if (side.engine_fonts && !detail::add_engine_fonts(all, error)) return false;
    if (side.il && detail::from_engine(rt.dir, rt.json, "dotnet")) {
        if (platform != host_platform()) {
            error = "the runtime at " + rt.dir + " holds no .NET runtime, which a server or CoreCLR build ships, and this engine's own is for " + host_platform();
            return false;
        }
        if (!detail::add_engine_dotnet(all, error)) return false;
    }
    // the server is a player of its own where a module has code of one side alone (manual 28, "Server code never ships in a client")
    const std::string server_folder = side.server ? detail::string_or_empty(rt.json, "server_player") : std::string();
    bool server_selected = false, framework_selected = false;
    const auto take = [&](const std::string& folder, const std::string& f, std::string& source, bool& selected) {
        const std::string own = platform::join(rt.dir, folder + "/" + f);
        if (!platform::exists(own)) return;
        source = own;
        if (!f.starts_with("symbols/")) selected = true;
    };
    for (auto& [f, source] : all) {
        // the NativeAOT pack compiles the game and never ships
        if (f.starts_with("framework/") || f.starts_with("nuget/") || f.starts_with("server/")) continue;
        if (!server_folder.empty()) take(server_folder, f, source, server_selected);
        if (side.framework) take("framework", f, source, framework_selected);
        if (f.starts_with("symbols/")) symbols.push_back(std::move(source));
        else files.emplace_back(std::move(f), std::move(source));
    }
    if (!server_folder.empty() && !server_selected) {
        error = "the runtime at " + rt.dir + " names a server player and holds none in " + server_folder + "/: " + detail::runtime_rebuild_hint(rt.dir, engine_root_directory(), platform);
        return false;
    }
    if (side.framework && !framework_selected) {
        error = "settings.framework requires a Jage.Framework player in " + rt.dir;
        return false;
    }
    return true;
}

// The empty folders at and below `rel` in the held `out` removed deepest first; true when `rel` holds nothing afterwards.
bool remove_empty_folders_below(const platform::HeldFolder& held, const std::string& out, const std::string& rel) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory_all(rel.empty() ? out : platform::join(out, rel), entries)) return false;
    std::size_t left = entries.size();
    std::string ignored;
    for (const platform::FileInfo& e : entries) {
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory && !e.link && remove_empty_folders_below(held, out, r) && held.remove_below(r, ignored, true)) --left;
    }
    return left == 0;
}

std::string relative_to(std::string_view root, std::string_view path) {
    const std::string r = platform::normalize(root), p = platform::normalize(path);
    return p.size() > r.size() && p.starts_with(r) && p[r.size()] == '/' ? p.substr(r.size() + 1) : p;
}

bool is_hex16(std::string_view s) {
    return s.size() == 16 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

void strings_of(const Value& v, std::vector<std::string>& out) {
    if (v.type() == Type::String) out.push_back(v.as_string());
    else if (v.type() == Type::Array) for (const Value& x : v.as_array()) strings_of(x, out);
    else if (v.type() == Type::Object) for (const auto& [k, x] : v.as_object()) strings_of(x, out);
}

// strings_of without a SpriteRenderer's or a SpriteMask's sprite: it draws from its atlas, so naming it keeps no member's source
void strings_besides_sprites(const Value& v, std::vector<std::string>& out) {
    if (v.type() == Type::String) out.push_back(v.as_string());
    else if (v.type() == Type::Array) for (const Value& x : v.as_array()) strings_besides_sprites(x, out);
    else if (v.type() == Type::Object)
        for (const auto& [k, x] : v.as_object()) {
            if ((k == "SpriteRenderer" || k == "SpriteMask" || k == "TileRule2D" || k == "SpriteFrame2D") && x.type() == Type::Object) { for (const auto& [f, y] : x.as_object()) if (f != "sprite") strings_besides_sprites(y, out); }
            else strings_besides_sprites(x, out);
        }
}

// What an identity takes of one file; `program` is the hash of the game's program without what the build writes into it.
struct ClassFile { std::string path, hash, program; };

// The program goes first and without its name: the game's name, icon and version are no part of the runtime's identity.
core::Sha256 hash_class(std::span<const ClassFile> files) {
    core::Sha256Stream s;
    const auto line = [&](std::string_view path, std::string_view hash) { s.update(path); s.update(std::string_view("\t")); s.update(hash); s.update(std::string_view("\n")); };
    for (const ClassFile& f : files) if (!f.program.empty()) line("program", f.program);
    for (const ClassFile& f : files) if (f.program.empty()) line(f.path, f.hash);
    return s.finish();
}

core::Sha256 list_hash(const std::vector<BuildFile>& files, std::string_view cls) {
    std::vector<ClassFile> listed;
    for (const BuildFile& f : files) if (f.cls == cls) listed.push_back({f.path, f.hash.hex(), f.program ? f.program->hex() : std::string()});
    return hash_class(listed);
}

// <pack>.textures-<format> and <pack>.sprites open with <pack>'s key
std::string_view key_pack_name(std::string_view pack) { return pack.substr(0, pack.find('.')); }

std::string env_key_name(std::string_view pack) {
    std::string n = "JAGE_PACK_KEY_";
    for (const char c : pack) n.push_back(c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c == '-' ? '_' : c);
    return n;
}

// text names a file whole: a path separator, a quote, a bracket, a blank or the text's start before it, a character no file name holds after it
bool names_file(std::string_view text, std::string_view name) {
    if (name.empty()) return false;
    const auto name_char = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.' || c == '+' || c == '~' || static_cast<unsigned char>(c) >= 0x80; };
    for (std::size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1)) {
        const std::size_t end = at + name.size();
        const bool left = at == 0 || !name_char(text[at - 1]);
        const bool right = end == text.size() || !name_char(text[end]) || (text[end] == '.' && (end + 1 == text.size() || !name_char(text[end + 1])));
        if (left && right) return true;
    }
    return false;
}

// Asked right after the read of `path` failed: the message, with the system's reason, names `named` or else the path. Always false.
bool cannot_read(const std::string& path, std::string& error, const std::string& named = {}) {
    const std::string why = platform::read_failure(path);
    error = "cannot read " + (named.empty() ? path : named) + ": " + why;
    return false;
}

bool read_json(const std::string& path, Value& v, std::string& error) {
    std::string text;
    core::json::ParseError perr;
    if (!platform::read_text(path, text)) return cannot_read(path, error);
    if (!core::json::parse(text, v, perr)) { error = path + ": " + perr.message; return false; }
    return true;
}

// The files below `dir` and, apart, its links (dangling ones too), dot entries left out; a link is listed as itself and never entered.
// False when a folder cannot be listed, `unread` its path below the first `dir`.
bool list_out_entries(const std::string& dir, const std::string& rel, std::vector<std::string>& files, std::vector<std::string>& links, std::string& unread) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory_all(dir, entries)) { unread = rel; return false; }
    for (const platform::FileInfo& f : entries) {
        if (f.name.empty() || f.name[0] == '.') continue;
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (f.link) links.push_back(r);
        else if (f.directory && !list_out_entries(platform::join(dir, f.name), r, files, links, unread)) return false;
        else if (!f.directory) files.push_back(r);
    }
    return true;
}

constexpr std::string_view kOutMarker = ".jage-build";
constexpr std::string_view kOutLock = ".jage-build.lock";

// `inner` is `outer` or lies below it.
bool holds(std::string_view outer, std::string_view inner) {
    if (outer.empty() || !inner.starts_with(outer)) return false;
    return inner.size() == outer.size() || outer.back() == '/' || inner[outer.size()] == '/';
}

// The path with every link resolved; the part of it that does not exist yet stays as given below its nearest existing folder.
std::string resolved_spelling(const std::string& path) {
    std::string head = path, tail;
    while (!head.empty()) {
        if (const std::string r = platform::resolved_path(head); !r.empty()) return tail.empty() ? r : platform::join(r, tail);
        const std::string parent(platform::parent_path(head));
        if (parent.empty() || parent == head) break;
        const std::string name(platform::file_name(head));
        tail = tail.empty() ? name : name + "/" + tail;
        head = parent;
    }
    return path;
}

// --out as given and, when its links lead elsewhere, where they lead
std::string out_named(const std::string& out) {
    const std::string real = resolved_spelling(out);
    return real == out ? out : out + " (" + real + ")";
}

// After every link, --out is no file, not the project or a folder holding it, not in the project's assets, not the home folder or one holding it.
bool out_folder_allowed(const std::string& root, const std::string& out, std::string& error) {
    const std::string real = resolved_spelling(out), real_root = resolved_spelling(root);
    for (const auto& [r, d] : {std::pair{root, out}, std::pair{real_root, real}}) {
        if (holds(d, r)) { error = "--out " + out_named(out) + " is the project or holds it: build into a folder of its own, for example builds/<platform>"; return false; }
        if (holds(platform::join(r, "assets"), d)) { error = "--out " + out_named(out) + " lies in the project's assets folder: build into a folder of its own, for example builds/<platform>"; return false; }
    }
    for (const char* name : {"HOME", "USERPROFILE"}) {
        std::string home;
        if (!platform::get_env(name, home) || home.empty()) continue;
        const std::string real_home = resolved_spelling(platform::normalize(home));
        if (holds(real, real_home)) { error = "--out " + out_named(out) + " is the home folder " + real_home + " or holds it: build into a folder of its own, for example builds/<platform>"; return false; }
    }
    if (platform::exists(out) && !platform::is_directory(out)) { error = "--out " + out_named(out) + " is a file, not a folder"; return false; }
    return true;
}

// Whose build folder --out is: the project's name, the platform and the project's id (project.json "id"), which a move or a copy keeps.
struct OutIdentity {
    std::string project, platform, id;
};

std::string out_marker_text(const OutIdentity& id) {
    return core::json::write(Value(Object{{"format", Value("jage-build-folder")}, {"project", Value(id.project)}, {"platform", Value(id.platform)}, {"id", Value(id.id)}})) + "\n";
}

enum class Marker : std::uint8_t { None, Idless, Read };

// The marker at `out`, never through a link: none of this format, one from before the project id (no "id"), or one read.
Marker read_marker(const std::string& out, OutIdentity& read) {
    const std::string path = platform::join(out, kOutMarker);
    Value marker;
    std::string ignored;
    if (platform::is_link(path) || !read_json(path, marker, ignored) || detail::string_or_empty(marker, "format") != "jage-build-folder") return Marker::None;
    read = {detail::string_or_empty(marker, "project"), detail::string_or_empty(marker, "platform"), detail::string_or_empty(marker, "id")};
    return read.id.empty() ? Marker::Idless : Marker::Read;
}

bool read_out_marker(const std::string& out, OutIdentity& read) { return read_marker(out, read) == Marker::Read; }

bool refuse_marked(const std::string& out, const OutIdentity& mine, const OutIdentity& theirs, std::string& error) {
    if (theirs.id == mine.id && theirs.platform == mine.platform) return true;
    const bool namesake = theirs.id != mine.id && theirs.project == mine.project;
    error = out_named(out) + " holds the " + theirs.platform + " build of " + theirs.project + (namesake ? ", another project of that name" : "") + ": refusing to replace it; build into a new or empty folder";
    return false;
}

// The manifest folder of an earlier build in --out: a manifest at its top or in the layout, or a bundle an exporter knows that names this project and platform or is the one the state names.
std::string find_earlier(const std::string& out, const std::string& layout, bool in_layout, const OutIdentity& id, const std::string& recorded_out) {
    std::string earlier, ignored;
    if (platform::exists(platform::join(out, "manifest.json"))) earlier = out;
    if (in_layout && platform::exists(platform::join(layout, "manifest.json"))) earlier = layout;
    std::vector<platform::FileInfo> existing;
    if (!earlier.empty() || !platform::list_directory(out, existing)) return earlier;
    for (const platform::FileInfo& e : existing)
        for (const Exporter* x : exporters()) {
            const std::string resources = x->earlier_layout(platform::join(out, e.name), e);
            Value m;
            if (resources.empty() || !read_json(platform::join(resources, "manifest.json"), m, ignored)) continue;
            const Value* named = m.find("identity");
            if (platform::normalize(resources) == recorded_out || (named != nullptr && detail::string_or_empty(*named, "project") == id.project && detail::string_or_empty(*named, "platform") == id.platform)) earlier = resources;
        }
    return earlier;
}

// The paths below --out that the earlier build's manifest lists, with the manifest and its signature.
std::set<std::string> earlier_files(const std::string& out, const std::string& earlier) {
    std::set<std::string> previous;
    if (earlier.empty()) return previous;
    const std::string rel = earlier.size() > out.size() ? earlier.substr(out.size() + 1) + "/" : std::string();
    Value manifest;
    std::string ignored;
    previous = {rel + "manifest.json", rel + "manifest.sig"};
    if (read_json(platform::join(earlier, "manifest.json"), manifest, ignored))
        if (const Value* list = manifest.find("files"); list != nullptr && list->type() == Type::Array)
            for (const Value& f : list->as_array()) previous.insert(platform::normalize(rel + detail::string_or_empty(f, "path")));
    return previous;
}

// The packaging around an earlier layout (a bundle's Info.plist and signature), by any exporter.
bool earlier_packaging(const std::string& earlier, const std::string& out, const std::string& path) {
    if (earlier.empty()) return false;
    for (const Exporter* x : exporters()) if (x->earlier_packaging(earlier, out, path)) return true;
    return false;
}

// The files the project's layout-extras folder puts beside the game, each with its source.
bool extras_sources(const scene::Project& project, const std::string& root, std::map<std::string, std::string>& sources, std::string& error) {
    std::vector<std::string> names;
    ProjectBounds bounds(project);
    if (std::string dir; bounds.keeps("layout-extras", dir) && !list_files(dir, "", names, error, &bounds, "layout-extras")) return false;
    for (const std::string& n : names) sources.emplace(n, platform::join(platform::join(root, "layout-extras"), n));
    return true;
}

bool same_bytes(const std::string& a, const std::string& b) {
    std::vector<std::uint8_t> x, y;
    return platform::read_file(a, x) && platform::read_file(b, y) && x == y;
}

// A package an exporter writes beside its layout (an Android .apk or .aab), named after the earlier build's product.
bool earlier_package(const ExportJob& job, const std::string& path, std::string_view product) {
    const std::size_t dot = path.rfind('.');
    return !product.empty() && dot != std::string::npos && job.earlier_own(path, true) && path.substr(0, dot) == app_file_name(product);
}

std::string unread_named(const std::string& out, const std::string& unread) {
    return unread.empty() ? out_named(out) + " cannot be listed" : out_named(out) + " holds the folder " + unread + ", which cannot be listed";
}

std::string first_names(const std::vector<std::string>& names) {
    std::string list;
    for (std::size_t i = 0; i < names.size() && i < 5; ++i) list += (i == 0 ? "" : ", ") + names[i];
    return list + (names.size() > 5 ? ", ..." : "");
}

// The build may empty --out: it carries this build's marker, holds only dot entries, or holds nothing but `earlier`, this project's build from before the marker (manual 28).
bool out_is_own(const std::string& out, const OutIdentity& id, const std::string& earlier, const std::string& recorded_out, const ExportJob& job,
                const std::map<std::string, std::string>& extras, std::string& error) {
    if (OutIdentity theirs; read_out_marker(out, theirs)) return refuse_marked(out, id, theirs, error);
    std::vector<platform::FileInfo> entries;
    std::vector<std::string> names;
    if (!platform::list_directory_all(out, entries)) {
        error = unread_named(out, "") + ": refusing to replace a folder the build cannot read; build into a new or empty folder";
        return false;
    }
    for (const platform::FileInfo& e : entries)
        if (!e.name.empty() && e.name[0] != '.') names.push_back(e.name);
    if (names.empty()) return true;
    Value m;
    std::string ignored;
    const Value* named = !earlier.empty() && read_json(platform::join(earlier, "manifest.json"), m, ignored) ? m.find("identity") : nullptr;
    const bool ours = !earlier.empty() && (platform::normalize(earlier) == recorded_out ||
                                           (named != nullptr && named->type() == Type::Object && detail::string_or_empty(*named, "project") == id.project && detail::string_or_empty(*named, "platform") == id.platform));
    if (!ours) {
        error = out_named(out) + " holds files and no earlier build of this project: refusing to replace it (it holds " + first_names(names) + "); build into a new or empty folder";
        return false;
    }
    // nothing but that build: its files, its packaging, the bundle it lies in, the exporter's own files, its packages by name and the project's extras by their bytes
    const std::set<std::string> previous = earlier_files(out, earlier);
    const std::string rel = earlier.size() > out.size() ? earlier.substr(out.size() + 1) : std::string();
    const std::string bundle = rel.empty() ? std::string() : rel.substr(0, rel.find('/')) + "/";
    const std::string product = named != nullptr && named->type() == Type::Object ? detail::string_or_empty(*named, "product") : std::string();
    std::vector<std::string> files, links, foreign;
    if (std::string unread; !list_out_entries(out, "", files, links, unread)) {
        error = unread_named(out, unread) + ": refusing to replace a folder the build cannot read; build into a new or empty folder";
        return false;
    }
    files.insert(files.end(), links.begin(), links.end());
    const auto extra = [&](const std::string& f) { const auto it = extras.find(f); return it != extras.end() && same_bytes(platform::join(out, f), it->second); };
    for (const std::string& f : files)
        if (!previous.contains(f) && !earlier_packaging(earlier, out, f) && !earlier_package(job, f, product) && !job.keep(f) && !extra(f) && (bundle.empty() || !f.starts_with(bundle))) foreign.push_back(f);
    if (foreign.empty()) return true;
    std::sort(foreign.begin(), foreign.end());
    error = out_named(out) + " holds an earlier build of this project and files of no build: refusing to replace it (it holds " + first_names(foreign) + "); move them out or build into a new or empty folder";
    return false;
}

// Marks --out as this project's build folder: made exclusively, never through a link; a marker another build made meanwhile is refused.
bool write_out_marker(const platform::HeldFolder& held, const std::string& out, const OutIdentity& id, std::string& error) {
    const std::string path = platform::join(out, kOutMarker), text = out_marker_text(id);
    if (std::string why; platform::is_link(path) && !held.remove_below(kOutMarker, why)) { error = "cannot remove the link " + path + ": " + why; return false; }
    bool there = false;
    if (platform::create_exclusive(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), &there, false)) return true;
    if (!there) { error = "cannot write " + path; return false; }
    OutIdentity theirs;
    const Marker found = read_marker(out, theirs);
    if (found == Marker::Read) return refuse_marked(out, id, theirs, error);
    // one from before the project id: the folder passed as unmarked under the lock, so the marker is renewed
    if (found == Marker::Idless && platform::remove_file(path) && platform::create_exclusive(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), nullptr, false)) return true;
    error = out_named(out) + " has a " + std::string(kOutMarker) + " that is no build's marker: refusing to replace it; build into a new or empty folder";
    return false;
}

// Holds --out's lock file for the rest of the build; a second build into the folder is refused while it is held. The file stays: removed, two builds could hold it.
bool lock_out(platform::FileLock& lock, const std::string& out, std::string& error) {
    if (lock.held()) return true;
    const std::string path = platform::join(out, kOutLock);
    if (!platform::create_directories(out)) { error = "cannot create " + out; return false; }
    bool busy = false;
    if (lock.acquire(path, &busy)) return true;
    error = busy ? "another build is writing into " + out_named(out) + ": let it end, or build into another folder" : "cannot lock " + path + (platform::is_link(path) ? ": a link is at its name" : "");
    return false;
}

// No machine path ships: the project root drops, any other absolute path keeps its file name.
std::string scrub(std::string s, const std::string& root) {
    for (std::size_t at; (at = s.find(root + "/")) != std::string::npos;) s.erase(at, root.size() + 1);
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const bool boundary = i == 0 || std::string_view(" \t'\"(=:,").find(s[i - 1]) != std::string_view::npos;
        const bool windows = i + 2 < s.size() && std::isalpha(static_cast<unsigned char>(s[i])) && s[i + 1] == ':' && (s[i + 2] == '/' || s[i + 2] == '\\');
        if (boundary && (s[i] == '/' || windows)) {
            std::size_t end = i;
            while (end < s.size() && std::string_view(" \t'\"),;").find(s[end]) == std::string_view::npos) ++end;
            const std::string token = s.substr(i, end - i);
            const std::size_t slash = token.find_last_of("/\\");
            if (std::count_if(token.begin(), token.end(), [](char ch) { return ch == '/' || ch == '\\'; }) >= 2) { out += token.substr(slash + 1); i = end; continue; }
        }
        out.push_back(s[i++]);
    }
    return out;
}

Value scrub_json(const Value& v, const std::string& root) {
    if (v.type() == Type::String) return Value(scrub(v.as_string(), root));
    if (v.type() == Type::Array) { Array a; for (const Value& x : v.as_array()) a.push_back(scrub_json(x, root)); return Value(std::move(a)); }
    if (v.type() == Type::Object) { Object o; for (const auto& [k, x] : v.as_object()) o.emplace_back(k, scrub_json(x, root)); return Value(std::move(o)); }
    return v;
}

// The shipped index record: a model's intermediates under cache/intermediate/<id>, the other kinds ship their source only.
Value record_json(const assets::AssetRecord& r, const std::string& root) {
    Object o;
    o.emplace_back("id", Value(r.id.str()));
    o.emplace_back("path", Value(r.path));
    o.emplace_back("hash", Value(r.content_hash.hex()));
    o.emplace_back("size", Value(r.size));
    o.emplace_back("modified", Value(std::int64_t{0}));
    o.emplace_back("importer_version", Value(static_cast<std::int64_t>(r.importer_version)));
    if (r.key_version != 0) o.emplace_back("key_version", Value(static_cast<std::int64_t>(r.key_version)));
    o.emplace_back("kind", Value(std::string(assets::kind_name(r.kind))));
    const bool model = r.kind == assets::Kind::Model;
    o.emplace_back("intermediate_dir", Value(model ? "cache/intermediate/" + r.id.str() : std::string()));
    Array files;
    if (model) for (const std::string& f : r.intermediate_files) files.emplace_back(f);
    o.emplace_back("files", Value(std::move(files)));
    if (!r.dependencies.empty()) {
        Array deps;
        for (const std::string& d : r.dependencies) deps.emplace_back(d);
        o.emplace_back("deps", Value(std::move(deps)));
    }
    o.emplace_back("imported", Value(r.imported));
    // the names the import gave, as the project's index keeps them (manual 10)
    Array subs;
    for (const assets::SubAsset& s : r.subassets) subs.emplace_back(s.name);
    o.emplace_back("subassets", Value(std::move(subs)));
    if (!r.error.empty()) o.emplace_back("error", Value(scrub(r.error, root)));
    if (!r.metadata.is_null()) o.emplace_back("metadata", scrub_json(r.metadata, root));
    return Value(std::move(o));
}

// The version this engine gives the data of a deriver; 0: it has no such deriver.
std::uint32_t deriver_version(std::string_view name) noexcept {
    for (const Deriver& d : derivers()) if (d.name == name) return d.version;
    return 0;
}

struct Collected {
    detail::LoadHeads heads;
    detail::LoadUses uses;
    std::shared_ptr<assets::PackageMounts> package_mounts;
    std::vector<PackItem> items;
    std::vector<Value> records;  // the shipped assets' index records, by path
    std::vector<std::string> fonts;  // the font assets, paths below assets/, sorted
    std::set<std::string> keep_texture_source;  // texture paths below assets/ that must keep their source file
    bool texture_format_packs = false;  // in: an Android client derives its textures once per player.android_textures format, each into a pack of its own
    struct TexturePackFile { std::string path, owner; Compression compression = Compression::None; };  // owner: the key of the item whose pack rules the blob follows, empty for none
    struct TexturePackFiles { std::string format, profile, table, pack; std::vector<TexturePackFile> files; };
    std::vector<TexturePackFiles> texture_packs;  // out: per format, its table and the blobs of its pack (paths below the project)
    struct SpriteBlob { std::string path, owner; std::vector<std::uint8_t> bytes; };  // owner: the key of the item whose pack rules the blob follows
    std::vector<SpriteBlob> sprite_blobs;  // the sprite pack's files (manual 28, "Sprite atlases")
    DerivedSources derived;  // the atlases' members and the blobs that carry another item's data, for the layout's check
    struct DerivedMeta {
        std::string deriver;
        std::uint32_t version = 0;
        std::set<std::string> inputs;
    };
    std::map<std::string, DerivedMeta, std::less<>> derivations;  // virtual content path -> deriver provenance
    void note_derivation(const std::string& path, std::string_view deriver, std::string_view input) {
        if (path.empty()) return;
        DerivedMeta& meta = derivations[path];
        if (meta.deriver.empty()) {
            meta.deriver = std::string(deriver);
            meta.version = deriver_version(deriver);
        }
        if (!input.empty()) meta.inputs.emplace(input);
    }
    scene::LeftOutFiles left_out;  // the scenes and asset files omitted by this build
    std::vector<std::string> excluded_assets;  // sorted asset paths omitted by scene or graph selection, or as the files of tools
    bool excluded_tool_files = false;
    std::set<std::string> start_items;  // the keys of the items a start reads (manual 28, "Read ahead")
};

// a document the build ships: non-scenes always ship, boot and persistent scenes always ship, development-only scenes ship only in --development builds
bool shipped(const scene::DocumentEntry& d, bool development) {
    return d.kind != "scene" || d.ship || d.boot || d.persistent || (development && d.ship_development);
}

// The folders of the development scenes a build leaves out.
scene::LeftOutFiles left_out_scenes(const scene::Project& p, bool development) {
    std::vector<std::string> folders;
    for (const scene::DocumentEntry& d : p.documents())
        if (d.ship_development && !shipped(d, development)) folders.push_back(d.path + "/");
    return scene::LeftOutFiles::of(std::move(folders), p);
}

// Takes the files of left-out scenes from those listed below a shipped one: its folder can hold theirs ("main" and "main/greybox").
void take_left_out(std::vector<std::string>& files, const std::string& folder, const scene::LeftOutFiles& left_out) {
    if (!left_out.empty()) std::erase_if(files, [&](const std::string& f) { return left_out.has(folder + "/" + f); });
}

bool validate_document_shipping(const scene::Project& p, std::string& error) {
    for (const scene::DocumentEntry& d : p.documents()) {
        if (!d.ship_development) continue;
        if (d.kind != "scene") {
            error = "document " + d.name + " is a " + d.kind + ", not a scene, and cannot set ship_development";
            return false;
        }
        if (d.boot) {
            error = "boot scene " + d.name + " always ships and cannot be development-only";
            return false;
        }
        if (d.persistent) {
            error = "persistent scene " + d.name + " always ships and cannot be development-only";
            return false;
        }
        if (d.ship) {
            error = "scene " + d.name + " sets both ship and ship_development: a development-only scene does not ship in normal builds";
            return false;
        }
    }
    return true;
}

bool validate_shader_census_scenes(const scene::Project& p, bool development, std::string& error) {
    const Value* build_settings = p.settings().find("build");
    const Value* spec = build_settings != nullptr && build_settings->type() == Type::Object ? build_settings->find("shader_census") : nullptr;
    const Value* runs = spec != nullptr && spec->type() == Type::Object ? spec->find("runs") : nullptr;
    if (runs == nullptr || runs->type() != Type::Array) return true;
    for (const Value& r : runs->as_array()) {
        if (r.type() != Type::Object) continue;
        const Value* sc = r.find("scene");
        if (sc == nullptr || sc->type() != Type::String || sc->as_string().empty()) continue;
        const scene::DocumentEntry* doc = p.document(sc->as_string());
        if (doc == nullptr || doc->kind != "scene") {
            error = "build.shader_census runs names scene " + sc->as_string() + ", which does not exist";
            return false;
        }
        if (!shipped(*doc, development)) {
            error = "build.shader_census runs names scene " + sc->as_string() + ", which does not ship in this build";
            return false;
        }
    }
    return true;
}

std::string filtered_manifest_text(const assets::Manifest& manifest, const std::set<std::uint64_t>& excluded_ids, const Object& omitted_shaders) {
    std::vector<const assets::ManifestEntry*> kept;
    for (const assets::ManifestEntry& e : manifest.entries()) {
        if (!excluded_ids.contains(e.id.value)) kept.push_back(&e);
    }
    std::sort(kept.begin(), kept.end(), [](const assets::ManifestEntry* a, const assets::ManifestEntry* b) {
        return a->path < b->path || (a->path == b->path && a->id.value < b->id.value);
    });
    Object root;
    root.emplace_back("version", Value(1));
    root.emplace_back("default_licence", Value(std::string(manifest.default_licence())));
    Array arr;
    for (const assets::ManifestEntry* e : kept) arr.emplace_back(assets::Manifest::to_json(*e));
    root.emplace_back("entries", Value(std::move(arr)));
    if (!omitted_shaders.empty()) root.emplace_back("omitted_shaders", Value(omitted_shaders));
    return core::json::write(Value(std::move(root))) + "\n";
}

auto asset_resolver(assets::Database& db) {
    std::map<std::uint64_t, std::size_t> by_id;  // asset and sub-asset ids to records
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        const assets::AssetRecord& r = db.records()[i];
        by_id[r.id.value] = i;
        for (const assets::SubAsset& s : r.subassets) by_id[s.id.value] = i;
        // a sub-asset a re-import renamed, by its old id (manual 10, "Renamed sub-assets")
        if (const assets::ManifestEntry* e = db.manifest().find(r.id)) for (const assets::SubAssetAlias& a : e->aliases) by_id[a.id.value] = i;
    }
    return [&db, by_id = std::move(by_id)](const std::string& s) -> long {
        if (is_hex16(s)) { const auto it = by_id.find(assets::AssetId::parse(s).value); return it == by_id.end() ? -1 : static_cast<long>(it->second); }
        std::string path = s;
        if (s.starts_with("guid:")) { const assets::ManifestEntry* m = db.manifest().find_legacy(s.substr(5)); if (m == nullptr) return -1; path = m->path; }
        if (path.empty() || path.find('.') == std::string::npos) return -1;
        const auto r = db.find_path(path);
        if (r == nullptr) return -1;
        const auto it = by_id.find(r->id.value);
        return it == by_id.end() ? -1 : static_cast<long>(it->second);
    };
}

template <class Resolve, class Visit>
void reach_assets(const assets::Database& db, const Resolve& resolve, std::vector<std::set<std::string>>& regions,
                  const std::string& region, const std::vector<std::string>& json_files, Visit visit, bool names_only = false) {
    std::vector<std::string> pending = json_files;
    std::ranges::sort(pending, std::greater<>{});
    std::set<std::string> direct_docs(json_files.begin(), json_files.end());
    std::set<std::string> visited;
    while (!pending.empty()) {
        const std::string file = pending.back();
        pending.pop_back();
        if (!visited.insert(file).second) continue;
        Value v;
        std::string ignored;
        if (!read_json(file, v, ignored)) continue;
        std::vector<std::string> strings;
        strings_of(v, strings);
        std::vector<long> links;
        for (const auto& str : strings) {
            const long idx = resolve(str);
            if (idx >= 0) links.push_back(idx);
            else if (str.starts_with("assets/")) {
                if (const auto inner = resolve(str.substr(7)); inner >= 0) links.push_back(inner);
            }
        }
        visit(v, strings, links, direct_docs.contains(file) ? std::string_view() : std::string_view(file));
        if (names_only) continue;
        for (const auto idx : links) {
            const assets::AssetRecord& r = db.records()[static_cast<std::size_t>(idx)];
            if (!regions[static_cast<std::size_t>(idx)].insert(region).second) continue;
            if (r.kind == assets::Kind::Document) pending.push_back(db.checked_file(r.path));
            // a model's images beside it: its own materials sample them
            if (r.kind == assets::Kind::Model) for (const std::string& dep : r.dependencies) if (const long d = resolve(dep); d >= 0) regions[static_cast<std::size_t>(d)].insert(region);
        }
    }
}

using MissingShaders = std::map<std::size_t, std::string>;

MissingShaders missing_shaders(const assets::Database& db, const std::atomic<bool>* stop = nullptr) {
    MissingShaders result;
    const auto shaders = renderer::material_shaders();
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (stop != nullptr && stop->load(std::memory_order_acquire)) return {};
        const auto& r = db.records()[i];
        if (!r.path.ends_with(".material.json")) continue;
        Value v;
        std::string ignored;
        if (!read_json(db.checked_file(r.path), v, ignored) || renderer::material_json_kind(v) != renderer::MaterialJsonKind::Plain) continue;
        const Value* shader = v.find("shader");
        if (!shader || shader->type() != Type::String) continue;
        if (std::ranges::find(shaders, shader->as_string()) == shaders.end())
            result.emplace(i, "assets/" + r.path + ": unknown material shader \"" + shader->as_string() + "\"");
    }
    return result;
}

// A game ships whole or not at all: a shipped document with an object that is in no file that reads refuses the build. A world's chunks are its index's.
bool documents_whole(const scene::Project& project, bool development, std::string& error) {
    std::string broken;
    for (const scene::DocumentEntry& d : project.documents()) {
        if (!shipped(d, development) || (d.kind != "scene" && d.kind != "prefab" && d.kind != "world")) continue;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string ignored;  // a document that does not load at all is named where the build reads it
        if (!project.load_document(d.name, doc, issues, ignored)) continue;
        for (const std::string& file : doc.lost()) {
            const auto why = std::ranges::find_if(issues, [&](const scene::Issue& i) { return i.file.ends_with("/" + file); });
            broken += "\n  " + d.kind + " " + d.name + ": " + file + ": " + (why != issues.end() ? why->message : std::string("does not read"));
        }
    }
    if (!broken.empty()) error = "objects of the game do not load, repair their files or take them out:" + broken;
    return broken.empty();
}

// What one asset names: its dependencies, the strings of its document, its graph's files, its includes and what a stylesheet or a markup file names.
template <class Resolve>
class AssetRefs {
public:
    AssetRefs(assets::Database& db, const Resolve& resolve) : db_(db), resolve_(resolve), atlas_of_(assets::sprite_atlas_members(db)) {
        for (const auto& [member, atlas] : atlas_of_)
            if (const long i = resolve(member); i >= 0) members_[atlas].push_back(static_cast<std::size_t>(i));
    }
    [[nodiscard]] const std::map<std::string, std::string, std::less<>>& atlas_of() const noexcept { return atlas_of_; }  // a member's path to its atlas's
    [[nodiscard]] const std::vector<std::size_t>& by_path() const {
        if (by_path_.empty()) {
            for (std::size_t i = 0; i < db_.records().size(); ++i) by_path_.push_back(i);
            std::ranges::sort(by_path_, [&](std::size_t a, std::size_t b) { return db_.records()[a].path < db_.records()[b].path; });
        }
        return by_path_;
    }
    [[nodiscard]] long at(const std::string& s) const {
        if (const long direct = resolve_(s); direct >= 0) return direct;
        return s.starts_with("assets/") ? resolve_(s.substr(7)) : -1;
    }
    static void mark_one(long target, std::vector<bool>& mark, std::vector<std::size_t>& queue) {
        if (target < 0 || mark[static_cast<std::size_t>(target)]) return;
        mark[static_cast<std::size_t>(target)] = true;
        queue.push_back(static_cast<std::size_t>(target));
    }
    void mark_named(const Value& v, std::vector<bool>& mark, std::vector<std::size_t>& queue) const {
        std::vector<std::string> strings;
        strings_of(v, strings);
        for (const std::string& s : strings) mark_one(at(s), mark, queue);
    }
    void run(std::vector<bool>& mark, std::vector<std::size_t>& queue, detail::LoadUses* uses = nullptr) const {
        while (!queue.empty()) {
            const std::size_t cur = queue.back();
            queue.pop_back();
            follow(cur, mark, queue, uses);
        }
    }

private:
    void follow(std::size_t idx, std::vector<bool>& mark, std::vector<std::size_t>& queue, detail::LoadUses* uses) const {
        const assets::AssetRecord& r = db_.records()[idx];
        const auto add = [&](long target) {
            if (uses && target >= 0) uses->name("asset:" + r.path, "asset:" + db_.records()[static_cast<std::size_t>(target)].path);
            mark_one(target, mark, queue);
        };
        // what a picture is made from is in its derived texture: the files a texture set or an alpha_map names do not ship for it
        if (r.kind != assets::Kind::Texture) for (const std::string& dep : r.dependencies) add(at(dep));
        if (const auto ait = members_.find(r.path); ait != members_.end()) {
            for (const std::size_t midx : ait->second) add(static_cast<long>(midx));
        }
        const std::string full = db_.checked_file(r.path);
        if (assets::is_texture_set_path(r.path)) return;
        if (r.kind == assets::Kind::Document || r.path.ends_with(".json")) {
            if (uses && uses->document_refs.contains(full)) {
                for (const auto target : uses->document_refs.at(full)) add(target);
            } else {
                Value v;
                std::string ignored;
                if (read_json(full, v, ignored)) {
                    std::vector<std::string> strings;
                    strings_of(v, strings);
                    for (const auto& str : strings) add(at(str));
                }
            }
        }
        std::string low_path = r.path;
        for (char& ch : low_path) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
        if (low_path.ends_with(".shadergraph.json") || low_path.ends_with(".shadersubgraph.json")) {
            shadergraph::Graph g;
            std::string gerr;
            if (shadergraph::load_graph(full, g, gerr)) {
                const std::string dir(platform::parent_path(r.path));
                for (const shadergraph::Node& n : g.nodes) {
                    const bool sub = n.kind == "SubGraph";
                    const std::string ref = sub ? n.setting("subgraph") : n.kind == "CustomFunction" && n.setting("source_type", "string") == "file" ? n.setting("file") : std::string();
                    if (!ref.empty()) add(at(ref.starts_with("guid:") ? ref : db_.canonical_path(dir.empty() ? ref : dir + "/" + ref)));
                }
            }
        }
        const std::string_view ext = platform::extension(low_path);
        if (ext == ".slang" || ext == ".slangh" || ext == ".hlsl") {
            const std::string dir(platform::parent_path(r.path));
            std::string text;
            if (platform::read_text(full, text))
                for (const std::string& name : shaders::include_names(text)) {
                    add(at(db_.canonical_path(dir.empty() ? name : dir + "/" + name)));
                    add(at(db_.canonical_path(name)));
                }
        }
        if (ext == ".uss" || ext == ".uxml" || ext == ".xml" || ext == ".html") {
            std::string text;
            if (platform::read_text(full, text)) {
                for (const auto j : by_path()) {
                    if (!uses && mark[j]) continue;
                    const assets::AssetRecord& cand = db_.records()[j];
                    if (names_file(text, cand.path) || text.find(cand.id.str()) != std::string::npos) add(static_cast<long>(j));
                }
            }
        }
    }

    assets::Database& db_;
    const Resolve& resolve_;
    mutable std::vector<std::size_t> by_path_;
    std::map<std::string, std::string, std::less<>> atlas_of_;
    std::map<std::string, std::vector<std::size_t>, std::less<>> members_;
};

struct ExcludedAssetsResult {
    Object omitted_shaders;
    std::vector<bool> excluded_asset;
    std::set<std::string> excluded_paths;
    std::set<std::uint64_t> excluded_ids;
    bool tool_files = false;  // some of them are files of tools
    std::set<std::string> renderer_shaders;
};

bool renderer_shader_files(const scene::Project& project, const Value* profile, const assets::Database& db, std::set<std::string>& files, std::string& error) {
    std::set<std::string> programs;
    for (const std::string& tier : renderer::quality_tier_names(project.settings(), nullptr)) {
        for (const auto& layer : renderer::renderer_layers(project.settings(), profile, tier)) {
            const Value* features = layer.keys.find("features");
            if (!features || features->type() != Type::Array) continue;
            for (const Value& feature : features->as_array()) {
                if (!renderer::is_feature_entry(feature, "FullScreenPass")) continue;
                const Value* shader = feature.find("shader");
                if (!shader || shader->as_string().empty()) { error = "FullScreenPass needs a shader"; return false; }
                programs.insert(shader->as_string());
            }
        }
    }
    for (const std::string& shader : programs) {
        std::vector<std::string> inputs;
        if (!shaders::project_shader_files(*project.resolved_root(), shader, inputs, error)) {
            error = "FullScreenPass shader " + shader + ": " + error;
            return false;
        }
        for (const std::string& input : inputs)
            files.insert(input.starts_with("assets/") ? "assets/" + db.canonical_path(input.substr(7)) : input);
    }
    return true;
}

bool shader_path_matches(std::string_view rule, std::string_view path) noexcept {
    return rule.ends_with("/**") ? path.starts_with(rule.substr(0, rule.size() - 2)) : rule == path;
}

enum class GraphCollection { Ignore, Play, Pack };

template <class Resolve>
bool compute_excluded_assets(const std::string& root, const scene::Project& p, ProjectBounds& bounds,
                                         assets::Database& db, const Resolve& resolve, const Value& globals,
                                         std::string_view build_profile,
                                         const std::vector<std::string>& shipped_json_files,
                                         const std::vector<std::string>& dev_excluded_json_files,
                                         const std::vector<std::string>& plain_unshipped_json_files,
                                         ExcludedAssetsResult& out, std::string& error, GraphCollection graphs_for, bool derived_textures, std::vector<std::string>& warnings,
                                         detail::LoadUses* uses = nullptr, bool recording = false) {
    out.omitted_shaders.clear();
    out.excluded_asset.assign(db.records().size(), false);
    out.excluded_paths.clear();
    out.excluded_ids.clear();
    // the files of tools are no part of a game, whether this engine holds the tools or not
    if (const auto tools = db.tools(); !tools->empty())
        for (std::size_t i = 0; i < db.records().size(); ++i)
            if (assets::tool_file_of(*tools, db.records()[i].path)) {
                out.excluded_asset[i] = true;
                out.excluded_paths.insert(db.records()[i].path);
                out.excluded_ids.insert(db.records()[i].id.value);
                out.tool_files = true;
            }
    std::vector<std::string> keep_asset_rules;
    const auto read_keep_assets = [&](const Value& settings_obj) -> bool {
        if (settings_obj.type() != Type::Object) return true;
        const Value* b = settings_obj.find("build");
        if (b == nullptr || b->type() != Type::Object) return true;
        const Value* ka = b->find("keep_assets");
        if (ka == nullptr) return true;
        if (ka->type() != Type::Array) {
            error = "settings.build.keep_assets must be an array of asset paths or folder prefixes";
            return false;
        }
        for (const Value& entry : ka->as_array()) {
            if (entry.type() != Type::String || entry.as_string().empty()) {
                error = "settings.build.keep_assets entries must be non-empty strings";
                return false;
            }
            keep_asset_rules.push_back(entry.as_string());
        }
        return true;
    };
    if (!read_keep_assets(p.settings())) return false;
    const Value* profile = nullptr;
    for (const scene::Profile& pr : p.profiles()) if (pr.name == build_profile) profile = &pr.settings;
    if (profile && !read_keep_assets(*profile)) return false;
    if (graphs_for == GraphCollection::Pack && !renderer_shader_files(p, profile, db, out.renderer_shaders, error)) return false;

    const Value* build = p.settings().find("build");
    const Value* shaders = graphs_for != GraphCollection::Ignore && build ? build->find("include_shaders") : nullptr;
    const AssetRefs refs(db, resolve);
    std::vector<std::size_t> graphs, included;
    if (graphs_for != GraphCollection::Ignore) {
        for (const auto i : refs.by_path())
            if (db.records()[i].path.ends_with(".shadergraph.json")) graphs.push_back(i);
    }
    if (shaders) {
        if (shaders->type() != Type::Array) { error = "settings.build.include_shaders must be an array of graph paths"; return false; }
        for (const Value& rule : shaders->as_array()) {
            if (rule.type() != Type::String) { error = "settings.build.include_shaders needs paths relative to assets/"; return false; }
            const auto before = included.size();
            for (const auto i : graphs)
                if (shader_path_matches(rule.as_string(), db.records()[i].path)) included.push_back(i);
            if (included.size() == before) {
                error = "settings.build.include_shaders: no shader graph matches \"" + rule.as_string() + "\" below assets/";
                return false;
            }
        }
    }
    // what a picture is made from is in its derived texture: such a file ships where something else names it, or below Resources
    std::vector<std::size_t> parts;
    if (derived_textures)
        for (const assets::AssetRecord& r : db.records()) {
            if (r.kind != assets::Kind::Texture) continue;
            for (const std::string& dep : r.dependencies) if (const long i = refs.at(dep); i >= 0 && assets::resource_key(db.records()[static_cast<std::size_t>(i)].path).empty()) parts.push_back(static_cast<std::size_t>(i));
        }
    const bool strip = !dev_excluded_json_files.empty() || !graphs.empty() || !parts.empty();
    const Value* recorded = !recording && build ? build->find("recorded_loads") : nullptr;
    if (!strip && !uses && !recorded) return true;
    const auto item = [&](std::size_t i) { return "asset:" + db.records()[i].path; };
    const auto named = [&](const std::string& user, long i) {
        if (uses && i >= 0) {
            const auto key = item(static_cast<std::size_t>(i));
            uses->root(key, user);
            auto& need = uses->items[key];
            if (need.order == SIZE_MAX && !user.starts_with("sequence:")) need.order = uses->next++;
        }
    };
    auto trace_json_refs = [&](const std::vector<std::string>& json_files, std::vector<bool>& mark) {
        std::vector<std::size_t> queue;
        for (const std::string& file : json_files) {
            Value v;
            std::string ignored;
            if (read_json(file, v, ignored)) refs.mark_named(v, mark, queue);
        }
        refs.run(mark, queue);
    };
    std::vector<bool> excluded_refs(db.records().size(), false);
    std::vector<bool> shipped_refs(db.records().size(), false);
    trace_json_refs(dev_excluded_json_files, excluded_refs);
    for (const std::size_t i : parts) excluded_refs[i] = true;
    if (!uses || recording) trace_json_refs(shipped_json_files, shipped_refs);
    std::vector<std::size_t> seed_queue;
    if (uses) {
        for (const auto i : refs.by_path()) {
            const auto& path = db.records()[i].path;
            if (!excluded_refs[i] && path.ends_with(".sequence.json")) named("sequence:" + path, static_cast<long>(i));
            if (recording && shipped_refs[i]) named("documents", static_cast<long>(i));
            if (uses->items.contains(item(i))) refs.mark_one(static_cast<long>(i), shipped_refs, seed_queue);
        }
        for (const auto& [member, atlas] : refs.atlas_of()) uses->edges["asset:" + member].push_back("asset:" + atlas);
    }
    for (const auto i : included) {
        named("shaders", static_cast<long>(i));
        refs.mark_one(static_cast<long>(i), shipped_refs, seed_queue);
    }
    const auto seed_value = [&](const Value& val, const std::string& user = "settings") {
        std::vector<std::string> strings;
        strings_of(val, strings);
        for (const auto& str : strings) {
            const auto i = refs.at(str);
            named(user, i);
            refs.mark_one(i, shipped_refs, seed_queue);
        }
    };
    const auto settings = [&](const Value& value) {
        for (const auto& [key, member] : value.as_object()) {
            if (key == "build") {
                for (const auto& [option, arg] : member.as_object()) if (option != "recorded_loads") seed_value(arg, option);
            } else seed_value(member, "common");
        }
    };
    settings(p.settings());
    for (const scene::Profile& pr : p.profiles()) settings(pr.settings);
    for (const std::string& path : out.renderer_shaders) {
        if (!path.starts_with("assets/")) continue;
        const auto i = refs.at(path.substr(7));
        named("shaders", i);
        refs.mark_one(i, shipped_refs, seed_queue);
    }
    seed_value(globals, "common");  // the project's shader globals ship with their textures
    for (const std::string& rule_raw : keep_asset_rules) {
        std::string rule = rule_raw;
        if (rule.starts_with("assets/")) rule.erase(0, 7);
        named("keep_assets", refs.at(rule));
        refs.mark_one(refs.at(rule), shipped_refs, seed_queue);
        if (rule.ends_with('/')) {
            for (const auto i : refs.by_path()) {
                if (db.records()[i].path.starts_with(rule)) {
                    named("keep_assets", static_cast<long>(i));
                    refs.mark_one(static_cast<long>(i), shipped_refs, seed_queue);
                }
            }
        }
    }
    std::vector<std::string> loc_files;
    if (bounds.keeps("localization") && !list_files(platform::join(root, "localization"), "", loc_files, error, &bounds, "localization")) return false;
    std::ranges::sort(loc_files);
    for (const std::string& lf : loc_files) {
        if (!lf.ends_with(".json") || std::count(lf.begin(), lf.end(), '/') > 1) continue;
        Value lv;
        std::string ignored;
        if (read_json(platform::join(platform::join(root, "localization"), lf), lv, ignored)) seed_value(lv, "localization:" + lf);
    }
    if (uses) {
        std::ranges::sort(seed_queue, [&](std::size_t a, std::size_t b) { return db.records()[a].path > db.records()[b].path; });
        refs.run(shipped_refs, seed_queue, uses);
        uses->spread();
        if (recording) return true;
    }
    if (recorded) {
        std::string full, folded, reason;
        Value paths;
        if (recorded->type() != Type::String || !platform::fold_relative(recorded->as_string(), folded, reason) || !bounds.keeps(folded, full)) {
            error = "settings.build.recorded_loads needs a file inside the project";
            return false;
        }
        if (!read_json(full, paths, error)) return false;
        if (paths.type() != Type::Array) { error = "settings.build.recorded_loads needs an array of project paths"; return false; }
        std::set<std::string> sorted;
        for (const auto& entry : paths.as_array()) {
            if (entry.type() != Type::String || !entry.as_string().starts_with("assets/") ||
                !platform::fold_relative(entry.as_string().substr(7), folded, reason) || folded != entry.as_string().substr(7)) {
                error = "settings.build.recorded_loads needs paths below assets/";
                return false;
            }
            sorted.insert(entry.as_string().substr(7));
        }
        for (const auto& path : sorted) {
            const long i = resolve(path);
            if (i < 0 || shipped_refs[static_cast<std::size_t>(i)]) continue;
            named("recording", i);
            refs.mark_one(i, shipped_refs, seed_queue);
        }
        refs.run(shipped_refs, seed_queue, uses);
        if (uses) uses->spread();
    }
    if (!strip) return true;
    if (!plain_unshipped_json_files.empty()) trace_json_refs(plain_unshipped_json_files, shipped_refs);
    // an asset no development scene reaches ships with everything it names; a font ships always, for text falls back to every font of the project
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (graphs_for != GraphCollection::Ignore && db.records()[i].path.ends_with(".shadergraph.json")) continue;
        if (!excluded_refs[i] || db.records()[i].kind == assets::Kind::Font) {
            shipped_refs[i] = true;
            seed_queue.push_back(i);
        }
    }
    refs.run(shipped_refs, seed_queue);
    std::map<std::string, std::string> omitted;
    std::size_t unreferenced = 0;
    for (const auto i : graphs) {
        if (shipped_refs[i] || excluded_refs[i]) continue;
        if (!shaders) {
            ++unreferenced;
            refs.mark_one(static_cast<long>(i), shipped_refs, seed_queue);
            continue;
        }
        excluded_refs[i] = true;
        if (graphs_for != GraphCollection::Pack) continue;
        const std::string& path = db.records()[i].path;
        shadergraph::Graph graph;
        std::string ignored;
        if (shadergraph::load_graph(db.checked_file(path), graph, ignored) && !graph.name.empty()) {
            auto& first = omitted[renderer::graph_menu_name(graph)];
            if (first.empty() || path < first) first = path;
        }
    }
    for (const auto& [name, path] : omitted) out.omitted_shaders.emplace_back(name, Value(path));
    if (unreferenced != 0) {
        const char* count = unreferenced == 1 ? " unreferenced shader graph ships" : " unreferenced shader graphs ship";
        warnings.push_back(std::to_string(unreferenced) + count + " because settings.build.include_shaders is absent. Set it to [] to ship only referenced graphs.");
        refs.run(shipped_refs, seed_queue);
    }
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (excluded_refs[i] && !shipped_refs[i]) {
            out.excluded_asset[i] = true;
            out.excluded_paths.insert(db.records()[i].path);
            out.excluded_ids.insert(db.records()[i].id.value);
        }
    }
    return true;
}

// What the game's screens leave out: the player reads the shipped text with this parser (manual 13, "A fault in a sheet").
void warn_ui_text(const std::string& shipped, const std::string& file, std::vector<std::string>& warnings) {
    std::string text;
    if (!assets::is_ui_text_path(shipped) || !platform::read_text(file, text)) return;
    for (const ui::MarkupIssue& i : ui::ui_text_issues(shipped, text)) warnings.push_back(shipped + ":" + std::to_string(i.line) + ": " + i.message);
}

// The items a start reads, by key: the boot and the persistent scenes with their prefabs, what they and the settings reach, and the project's own files.
template <class Resolve>
std::set<std::string> start_items(const scene::Project& p, assets::Database& db, const Resolve& resolve, const std::vector<std::set<std::string>>& regions,
                                  const std::map<std::string, std::set<std::string>>& prefabs_of, const Value& globals, std::string_view build_profile, bool server) {
    std::set<std::string> docs, out;
    std::vector<std::string> pending;
    // a world's region is all its chunks, which stream later: of a world that boots only its own document
    for (const scene::DocumentEntry& d : p.documents()) {
        if (!d.boot && !d.persistent) continue;
        if (d.kind == "world") out.insert("document:" + d.name);
        else pending.push_back(d.name);
    }
    while (!pending.empty()) {
        const std::string name = std::move(pending.back());
        pending.pop_back();
        if (!docs.insert(name).second) continue;
        out.insert("document:" + name);
        if (const auto it = prefabs_of.find(name); it != prefabs_of.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
    const AssetRefs refs(db, resolve);
    std::vector<bool> mark(db.records().size(), false);
    std::vector<std::size_t> queue;
    for (std::size_t i = 0; i < regions.size(); ++i)
        if (std::ranges::any_of(regions[i], [&](const std::string& region) { return docs.contains(region); })) refs.mark_one(static_cast<long>(i), mark, queue);
    // the build's own settings name what ships, not what a start reads
    const auto settings = [&](const Value& v) {
        if (v.type() != Type::Object) return;
        for (const auto& [key, member] : v.as_object()) if (key != "build") refs.mark_named(member, mark, queue);
    };
    settings(p.settings());
    for (const scene::Profile& pr : p.profiles()) if (pr.name == build_profile) settings(pr.settings);
    refs.mark_named(globals, mark, queue);
    refs.run(mark, queue);
    // a server ships the media its scenes name and opens none of it to draw or to play
    const auto read = [&](const assets::AssetRecord& r) {
        return !server || (r.kind != assets::Kind::Model && r.kind != assets::Kind::Texture && r.kind != assets::Kind::Vector && r.kind != assets::Kind::Audio && r.kind != assets::Kind::Font);
    };
    for (std::size_t i = 0; i < mark.size(); ++i) if (mark[i] && read(db.records()[i])) out.insert("asset:" + db.records()[i].path);
    if (server) return out;
    // a sprite draws from its atlas, whose pages the atlas's item ships
    for (const auto& [member, atlas] : refs.atlas_of())
        if (const long i = resolve(member); i >= 0 && mark[static_cast<std::size_t>(i)]) out.insert("asset:" + atlas);
    return out;
}

// A world's chunks are items of their own, chunk:<world>/<key>: the build's baked package of its target (filled in later).
bool collect(std::string_view project, Collected& c, std::vector<std::string>& warnings, std::string& error, BuildResult* stats, bool server = false, std::string_view requested_texture_profile = renderer::kBindTextureProfile, std::string_view build_profile = "desktop", std::string_view effective_family = "desktop", const std::function<void(std::string_view, double)>* stage_ended = nullptr, bool development = false, const std::optional<std::string>& textures_by_path_cli = std::nullopt, std::span<const std::string> extra_assemblies = {}, std::span<const std::string> extra_modules = {}) {
    const std::string root = platform::normalize(project);
    StageClock clock(stats, stage_ended);
    scene::Project p;
    if (!p.open(root, error)) return false;
    if (!validate_document_shipping(p, error)) return false;
    assets::TexturePacks texture_packs;
    if (c.texture_format_packs && !server && !assets::read_texture_packs(p.settings(), texture_packs, error)) return false;
    const std::string_view texture_profile = c.texture_format_packs && !server ? assets::texture_format_profile(texture_packs.formats.front()) : requested_texture_profile;
    ProjectBounds bounds(p);
    c.package_mounts = assets::PackageMounts::open(root);
    assets::Database db(p.resolved_root());
    if (!db.open()) {
        error = db.package_refusal();
        if (error.empty()) error = "the asset database of " + root + " did not open";
        return false;
    }
    // a build assigns no asset ids: a source the manifest does not list refuses it before any import
    db.set_listing(assets::Listing::Refuse);
    if (std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) { error = std::move(refusal); return false; }
    db.scan();
    (void)db.save();
    clock.end("scan");
    if (stats != nullptr) stats->imports_run = db.imports_run();
    for (const assets::Issue& i : db.issues()) if (!i.id.valid()) { error = i.reason; return false; }
    // the lines of a sheet or a markup file: warn_ui_text names them for the files that ship
    for (const assets::Issue& i : db.issues()) if (!assets::is_ui_text_path(i.path) || !i.reason.starts_with("line ")) warnings.push_back("asset " + i.path + ": " + i.reason);

    // advice of a module on the project's files, as jage assets scan prints it
    for (const assets::ImportCheck& check : assets::import_checks.all()) check.check(db, warnings);

    for (const assets::AliasedReference& a : assets::aliased_references(db)) warnings.push_back(a.document + " references " + a.old_name + " of " + a.asset + ", which is " + a.new_name + " now: it binds through the alias until re-pointed");
    for (const assets::StaleReference& r : assets::stale_references(db)) warnings.push_back(assets::stale_reference_text(r));
    const auto resolve = asset_resolver(db);
    std::vector<std::set<std::string>> regions(db.records().size());
    std::set<std::string> keep_texture_source;  // texture asset paths that have a reader other than planned materials
    auto mark_non_material_texture_refs = [&](const Value& v) {
        std::vector<std::string> strings;
        strings_besides_sprites(v, strings);
        for (const std::string& s : strings) {
            const long idx = resolve(s);
            if (idx >= 0 && db.records()[static_cast<std::size_t>(idx)].kind == assets::Kind::Texture) {
                keep_texture_source.insert(db.records()[static_cast<std::size_t>(idx)].path);
            }
        }
    };
    std::map<std::string, std::string, std::less<>> prefab_at;  // a prefab document's folder to its name
    for (const scene::DocumentEntry& d : p.documents()) if (d.kind == "prefab") prefab_at.emplace(platform::normalize(d.path), d.name);
    std::map<std::string, std::set<std::string>> prefabs_of;  // by document: the prefabs its files name
    renderer::GroupHeads head_choice;
    const auto reach = [&](const std::string& region, const std::string& key, const std::vector<std::string>& files, bool names_only = false) {
        bool shaped_lamps = false;
        renderer::LoadGroups groups;
        reach_assets(db, resolve, regions, region, files, [&](const Value& v, const auto& strings, const auto& links, std::string_view asset) {
            if (!asset.empty()) {
                c.uses.document_refs.try_emplace(std::string(asset), links);
                return;
            }
            for (const auto i : links) c.uses.name(key, "asset:" + db.records()[static_cast<std::size_t>(i)].path);
            for (const std::string& s : strings) {
                if (const auto it = prefab_at.find(s); it != prefab_at.end()) {
                    if (!names_only) prefabs_of[region].insert(it->second);
                    c.uses.name(key, "document:" + it->second);
                }
            }
            if (names_only) return;
            if (!server) groups.object(v);
            mark_non_material_texture_refs(v);
            shaped_lamps = shaped_lamps || renderer::has_shaped_lamps(v);
        }, names_only);
        if (!server) head_choice.select(db, groups);
        if (shaped_lamps && stats != nullptr && std::ranges::find(stats->shaped_lamp_documents, region) == stats->shaped_lamp_documents.end()) {
            stats->shaped_lamp_documents.push_back(region);
            std::ranges::sort(stats->shaped_lamp_documents);
        }
    };

    Value globals;
    // the textures of the project's shader globals load as a script's do
    if (const std::string file = platform::join(root, renderer::kShaderGlobalsFile); !server && platform::exists(file)) {
        renderer::ShaderGlobals values;
        std::vector<std::string> issues;
        std::string text;
        if (!read_json(file, globals, error)) return false;  // the game would ship without them
        if (!platform::read_text(file, text)) return cannot_read(file, error);
        if (!renderer::parse_shader_globals(text, values, issues)) { error = issues.empty() ? file + ": it cannot be read" : issues.front(); return false; }
        warnings.insert(warnings.end(), issues.begin(), issues.end());
        mark_non_material_texture_refs(globals);
    }
    bool left_out = false;
    std::set<std::string> shipped_doc_names;
    std::vector<std::string> shipped_json_files, dev_excluded_json_files, plain_unshipped_json_files;
    c.left_out = left_out_scenes(p, development);
    for (const scene::DocumentEntry& d : p.documents()) {
        std::vector<std::string> files, json_files;
        if (bounds.keeps(d.path) && !list_files(platform::join(root, d.path), "", files, error, &bounds, d.path)) return false;
        if (shipped(d, development)) take_left_out(files, d.path, c.left_out);
        const bool world = d.kind == "world";
        if (!shipped(d, development)) {
            left_out = true;
            auto& bucket = d.ship_development ? dev_excluded_json_files : plain_unshipped_json_files;
            for (const std::string& f : files)
                if (f.ends_with(".json")) bucket.push_back(platform::join(platform::join(root, d.path), f));
            continue;
        }
        shipped_doc_names.insert(d.name);
        PackItem it;
        it.key = "document:" + d.name;
        it.type = d.kind;
        it.folder = d.path;
        it.regions = {d.name};
        it.names = {d.name, d.path};
        for (const std::string& f : files) {
            // a world ships its chunks as packages and its far-field bake as proxy packages, never the folders
            if (world && (f.starts_with("chunks/") || f.starts_with("hlod/"))) continue;
            it.files.push_back(d.path + "/" + f);
            it.sources.push_back(d.path + "/" + f);
            if (f.ends_with(".json")) {
                const std::string full_json = platform::join(platform::join(root, d.path), f);
                json_files.push_back(full_json);
                shipped_json_files.push_back(full_json);
            }
        }
        auto& doc_need = c.uses.items[it.key];
        c.uses.root(it.key, d.kind + ":" + d.name);
        if (d.persistent) c.uses.root(it.key, "common");
        doc_need.order = c.uses.next++;
        reach(d.name, it.key, json_files);
        c.items.push_back(std::move(it));
        if (!world) continue;
        std::vector<platform::FileInfo> chunks;
        const std::string chunks_dir = platform::join(platform::join(root, d.path), "chunks");
        if (!platform::list_if_there(chunks_dir, chunks)) { error = "cannot read the folder " + chunks_dir + " to its end"; return false; }
        std::sort(chunks.begin(), chunks.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& ch : chunks) {
            if (!ch.directory || ch.name.empty() || ch.name[0] == '.') continue;
            PackItem ci;
            const std::string name = d.name + "/" + ch.name;
            ci.key = "chunk:" + name;
            ci.type = "chunk";
            ci.folder = d.path + "/chunks/" + ch.name;
            ci.regions = {d.name, name};
            ci.names = {name, ci.folder};
            std::vector<std::string> chunk_files, chunk_json;
            if (bounds.keeps(ci.folder) && !list_files(platform::join(root, ci.folder), "", chunk_files, error, &bounds, ci.folder)) return false;
            for (const std::string& f : chunk_files)
                if (f.ends_with(".json")) chunk_json.push_back(platform::join(platform::join(root, ci.folder), f));
            shipped_json_files.insert(shipped_json_files.end(), chunk_json.begin(), chunk_json.end());
            c.uses.root(ci.key, ci.key);
            c.uses.items[ci.key].order = c.uses.next++;
            reach(d.name, ci.key, chunk_json, server);
            c.items.push_back(std::move(ci));
        }
    }
    // One selection feeds the pack, its manifest and the shader census.
    ExcludedAssetsResult excluded;
    if (!compute_excluded_assets(root, p, bounds, db, resolve, globals, build_profile,
                                             shipped_json_files, dev_excluded_json_files, plain_unshipped_json_files,
                                             excluded, error, server ? GraphCollection::Ignore : GraphCollection::Pack,
                                             !server && renderer::profile_has_block_format(texture_profile), warnings, &c.uses)) return false;
    c.derived.renderer_shaders = std::move(excluded.renderer_shaders);
    const std::vector<bool>& excluded_asset = excluded.excluded_asset;
    const std::set<std::string>& excluded_paths = excluded.excluded_paths;
    const std::set<std::uint64_t>& excluded_ids = excluded.excluded_ids;
    c.uses.document_refs.clear();
    c.start_items = start_items(p, db, resolve, regions, prefabs_of, globals, build_profile, server);
    c.excluded_assets.assign(excluded_paths.begin(), excluded_paths.end());
    c.excluded_tool_files = excluded.tool_files;
    if (stats != nullptr) stats->excluded_assets = c.excluded_assets;
    for (const std::string& path : c.excluded_assets) c.left_out.paths.push_back("assets/" + path);
    std::ranges::sort(c.left_out.paths);
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (!excluded_asset[i] && db.records()[i].kind == assets::Kind::Font) c.fonts.push_back(db.records()[i].path);
    }

    if (!server) {
        std::string failures;
        const auto first_warning = warnings.size();
        for (const auto& [index, message] : missing_shaders(db)) {
            if (excluded_asset[index]) continue;
            if (regions[index].empty()) warnings.push_back(message);
            else {
                if (!failures.empty()) failures += "\n";
                failures += message;
            }
        }
        if (!failures.empty()) {
            for (std::size_t i = first_warning; i < warnings.size(); ++i) failures += "\nwarning: " + warnings[i];
            error = std::move(failures);
            return false;
        }
    }
    const std::string staged_prefix = development ? "build/shipped-project/dev-" : "build/shipped-project/";
    for (const char* f : {"project.json", "assets.manifest.json", renderer::kShaderGlobalsFile}) {
        if (server && std::string_view(f) == renderer::kShaderGlobalsFile) continue;
        std::string full;
        if (!bounds.keeps(f, full) || !platform::exists(full)) continue;
        PackItem it;
        it.key = std::string("file:") + f;
        it.type = "project";
        it.folder = f;
        it.names = {f};
        it.files = {f};
        it.sources = {f};
        // the shipped project.json lists only the scenes the build ships, and neither the project's id nor its release key, which no player reads
        if (std::string_view(f) == "project.json") {
            std::string text;
            if (!platform::read_text(full, text)) return cannot_read(full, error);
            Value doc;
            core::json::ParseError pe;
            const bool parsed = core::json::parse(text, doc, pe) && doc.type() == Type::Object;
            const bool own_members = parsed && (doc.find("id") != nullptr || doc.find("release_key") != nullptr);
            Value* settings = parsed ? doc.find("settings") : nullptr;
            Value* build = settings ? settings->find("build") : nullptr;
            const bool bakes = build && (build->find("bake_steps") || build->find("bake_timeouts"));
            if (parsed && (left_out || own_members || bakes || (settings && settings->find("editor_extensions")))) {
                if (bakes) { build->erase("bake_steps"); build->erase("bake_timeouts"); }
                if (settings) settings->erase("editor_extensions");
                if (left_out) {
                    if (Value* docs = doc.find("documents"); docs != nullptr && docs->type() == Type::Array) {
                        std::erase_if(docs->as_array(), [&](const Value& entry) {
                            const Value* n = entry.type() == Type::Object ? entry.find("name") : nullptr;
                            return n != nullptr && n->type() == Type::String && !shipped_doc_names.contains(n->as_string());
                        });
                    }
                }
                if (own_members) {
                    doc.erase("id");
                    doc.erase("release_key");
                }
                text = core::json::write(doc) + "\n";
                const std::string rel_copy = staged_prefix + "project.json";
                std::string copy;
                if (!p.cache_file(rel_copy, copy, error)) return false;
                if (!platform::create_directories(std::string(platform::parent_path(copy))) || !platform::write_text(copy, text)) { error = "cannot write the shipped project.json " + copy; return false; }
                it.sources = {"cache/" + rel_copy};
            }
        } else if (std::string_view(f) == "assets.manifest.json" && !excluded_ids.empty()) {
            const std::string text = filtered_manifest_text(db.manifest(), excluded_ids, excluded.omitted_shaders);
            const std::string rel_copy = staged_prefix + "assets.manifest.json";
            std::string copy;
            if (!p.cache_file(rel_copy, copy, error)) return false;
            if (!platform::create_directories(std::string(platform::parent_path(copy))) || !platform::write_text(copy, text)) { error = "cannot write the shipped assets.manifest.json " + copy; return false; }
            it.sources = {"cache/" + rel_copy};
        }
        c.items.push_back(std::move(it));
    }
    // the project's driver rows (player.android_drivers): refused here when a row is, shipped for the player to read over the engine's (manual 08, "Driver list")
    if (!server) {
        rhi::GraphicsPacks packs;
        if (!rhi::read_graphics_packs(p.settings(), packs, error)) return false;
        if (const core::json::Value* player = p.settings().find("player"))
            if (const core::json::Value* g = player->find("android_graphics")) {
                rhi::GraphicsChoice choice = rhi::GraphicsChoice::Auto;
                if (g->type() != core::json::Type::String || !rhi::parse_graphics_choice(g->as_string(), choice)) {
                    std::string shown = core::json::write(*g);
                    while (!shown.empty() && shown.back() == '\n') shown.pop_back();
                    error = "player.android_graphics is " + shown + ": auto, vulkan or gles";
                    return false;
                }
                if ((choice == rhi::GraphicsChoice::Vulkan && !packs.spirv) || (choice == rhi::GraphicsChoice::Gles && !packs.gles)) {
                    error = "player.android_graphics is " + g->as_string() + " and player.android_graphics_classes makes no " + (packs.gles ? "vulkan" : "gles") + " pack";
                    return false;
                }
            }
        rhi::DriverList rows;
        std::string drivers;
        if (!rhi::read_project_driver_list(p.settings(), root, rows, drivers, error)) return false;
        if (!drivers.empty()) {
            PackItem it;
            it.key = "file:" + drivers;
            it.type = "project";
            it.folder = drivers;
            it.names = {drivers};
            it.files = {drivers};
            it.sources = {drivers};
            c.items.push_back(std::move(it));
        }
    }
    // the localisation sources the player loads by path (manual 12): localization/source.json and localization/<source>/source.json with their languages
    std::vector<std::string> localization;
    if (bounds.keeps("localization") && !list_files(platform::join(root, "localization"), "", localization, error, &bounds, "localization")) return false;
    std::sort(localization.begin(), localization.end());
    for (const std::string& f : localization) {
        if (!f.ends_with(".json") || std::count(f.begin(), f.end(), '/') > 1) continue;  // the depths loc() reads
        PackItem it;
        it.key = "file:localization/" + f;
        it.type = "project";
        it.folder = "localization/" + f;
        it.names = {it.folder};
        it.files = {it.folder};
        it.sources = {it.folder};
        c.items.push_back(std::move(it));
    }

    const bool pack_derived_textures = !server && renderer::profile_has_block_format(texture_profile);
    // the buffers beside a glTF and the libraries beside an OBJ: the runtime reads the model's intermediate, never them
    std::set<std::string> model_buffers;
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (excluded_asset[i]) continue;
        const assets::AssetRecord& r = db.records()[i];
        if (r.kind == assets::Kind::Model) {
            for (const std::string& dep : r.dependencies) {
                if (platform::extension(dep) == ".bin" || platform::extension(dep) == ".mtl") model_buffers.insert(dep);
                else if (!pack_derived_textures) keep_texture_source.insert(dep);
            }
        }
        if (r.kind == assets::Kind::Texture && !assets::resource_key(r.path).empty()) keep_texture_source.insert(r.path);
    }
    // the models whose own file something opens by its path, and what does: a csg tree's mesh, or the project says so
    std::map<std::string, std::string, std::less<>> model_readers;
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (excluded_asset[i]) continue;
        const assets::AssetRecord& r = db.records()[i];
        if (r.kind == assets::Kind::Model) {
            const assets::ManifestEntry* me = db.manifest().find(r.id);
            const Value* k = me != nullptr ? me->settings.find("keep_source") : nullptr;
            if (k != nullptr && k->type() != Type::Bool) { error = "assets/" + r.path + ": keep_source is not a boolean"; return false; }
            if (k != nullptr && k->as_bool()) model_readers.insert_or_assign(r.path, "keep_source in its settings");
            continue;
        }
        if (!r.path.ends_with(".json")) continue;
        std::string text;
        Value v;
        core::json::ParseError ignored;
        if (!platform::read_text(db.checked_file(r.path), text) || text.find("\"mesh\"") == std::string::npos || !core::json::parse(text, v, ignored)) continue;
        std::vector<std::string> meshes;
        csg::tree_mesh_files(v, meshes);
        for (const std::string& file : meshes) {
            if (file.find('.') == std::string::npos) continue;  // an id opens no file
            std::string path = platform::normalize(file);
            if (path.starts_with("assets/")) path.erase(0, 7);
            long at = resolve(path);
            if (at < 0) at = resolve(platform::normalize(platform::join(std::string(platform::parent_path(r.path)), file)));
            if (at >= 0 && db.records()[static_cast<std::size_t>(at)].kind == assets::Kind::Model)
                model_readers.try_emplace(db.records()[static_cast<std::size_t>(at)].path, "the csg tree assets/" + r.path);
        }
    }
    if (!server) {
        std::set<std::string> terrain_layer_jsons;
        auto add_terrain_layers_json = [&](const Value& settings) {
            const Value* st = settings.find("streaming");
            if (st == nullptr || st->type() != Type::Object) return;
            const Value* cl = st->find("client");
            if (cl == nullptr || cl->type() != Type::Object) return;
            const Value* tl = cl->find("terrain_layers");
            if (tl == nullptr || tl->type() != Type::String) return;
            std::string rel = platform::normalize(tl->as_string());
            if (rel.starts_with("assets/")) rel.erase(0, 7);
            if (!rel.empty()) terrain_layer_jsons.insert(std::move(rel));
        };
        add_terrain_layers_json(p.settings());
        for (const scene::Profile& pr : p.profiles()) add_terrain_layers_json(pr.settings);
        // non-material readers that need texture source files: skybox materials, global shadergraph defaults, volumes, UI docs/stylesheets, other data assets
        std::vector<const assets::AssetRecord*> texture_records;
        for (std::size_t i = 0; i < db.records().size(); ++i) if (!excluded_asset[i] && db.records()[i].kind == assets::Kind::Texture) texture_records.push_back(&db.records()[i]);
        for (std::size_t i = 0; i < db.records().size(); ++i) {
            if (excluded_asset[i]) continue;
            const assets::AssetRecord& r = db.records()[i];
            if (r.kind == assets::Kind::Texture || r.kind == assets::Kind::Model || r.kind == assets::Kind::Audio || r.kind == assets::Kind::Font) continue;
            const std::string full = db.checked_file(r.path);
            if (r.path.ends_with(".material.json")) {
                Value v;
                std::string ignored;
                if (read_json(full, v, ignored) && !renderer::is_graph_material(v)) {
                    renderer::MaterialAsset ma;
                    if (ma.from_json(v, ignored) && ma.family() == renderer::MaterialFamily::Skybox) {
                        mark_non_material_texture_refs(v);
                    }
                }
                continue;
            }
            if (r.path.ends_with(".shadergraph.json")) {
                Value v;
                std::string ignored;
                if (read_json(full, v, ignored)) {
                    if (const Value* props = v.find("properties"); props != nullptr && props->type() == Type::Array) {
                        for (const Value& prop : props->as_array()) {
                            const Value* d = prop.find("declaration");
                            if (d != nullptr && d->type() == Type::String && d->as_string() == "global") mark_non_material_texture_refs(prop);
                        }
                    }
                }
                continue;
            }
            if (r.path.ends_with(".tileset.json")) {
                Value v;
                std::string ignored;
                if (read_json(full, v, ignored) && v.type() == Type::Object) {
                    for (const auto& [k, x] : v.as_object()) {
                        if (k == "tiles" && x.type() == Type::Array) {
                            for (const Value& t : x.as_array())
                                if (t.type() == Type::Object)
                                    for (const auto& [tk, tv] : t.as_object()) if (tk != "sprite") mark_non_material_texture_refs(tv);
                        } else {
                            mark_non_material_texture_refs(x);
                        }
                    }
                }
                continue;
            }
            if (r.path.ends_with(".json")) {
                if (terrain_layer_jsons.contains(r.path)) continue;
                Value v;
                std::string ignored;
                if (read_json(full, v, ignored)) mark_non_material_texture_refs(v);
                continue;
            }
            const std::string_view ext = platform::extension(r.path);
            if (ext == ".uss" || ext == ".uxml" || ext == ".xml" || ext == ".html" || ext == ".txt" || ext == ".cfg" || ext == ".yaml" || ext == ".toml" || ext == ".lua") {
                std::string text;
                if (!platform::read_text(full, text)) continue;
                for (const assets::AssetRecord* tr : texture_records) {
                    bool named = names_file(text, tr->path) || text.find(tr->id.str()) != std::string::npos;
                    // a sprite: source by its id or a renamed sprite's alias id (manual 13, "Sprite images") reads its texture's source too
                    for (const assets::SubAsset& sa : tr->subassets) named = named || (sa.name.starts_with("sprite:") && text.find(sa.id.str()) != std::string::npos);
                    if (const assets::ManifestEntry* entry = db.manifest().find(tr->id); entry != nullptr)
                        for (const assets::SubAssetAlias& al : entry->aliases) named = named || ((al.of.starts_with("sprite:") || al.name.starts_with("sprite:")) && text.find(al.id.str()) != std::string::npos);
                    if (named) {
                        keep_texture_source.insert(tr->path);
                        continue;
                    }
                    const std::string_view fname = platform::file_name(tr->path);
                    if (names_file(text, fname)) keep_texture_source.insert(tr->path);
                }
            }
        }
        // Localised sprite/image terms in localization/**/*.json read texture sources at run time when the language switches.
        for (const std::string& lf : localization) {
            if (!lf.ends_with(".json") || std::count(lf.begin(), lf.end(), '/') > 1) continue;
            const std::string full = platform::join(platform::join(root, "localization"), lf);
            std::string text;
            if (!platform::read_text(full, text)) continue;
            Value v;
            std::string ignored;
            if (read_json(full, v, ignored)) mark_non_material_texture_refs(v);
            for (const assets::AssetRecord* tr : texture_records) {
                bool named = names_file(text, tr->path) || text.find(tr->id.str()) != std::string::npos;
                for (const assets::SubAsset& sa : tr->subassets) named = named || (sa.name.starts_with("sprite:") && text.find(sa.id.str()) != std::string::npos);
                if (const assets::ManifestEntry* entry = db.manifest().find(tr->id); entry != nullptr)
                    for (const assets::SubAssetAlias& al : entry->aliases) named = named || ((al.of.starts_with("sprite:") || al.name.starts_with("sprite:")) && text.find(al.id.str()) != std::string::npos);
                if (named) keep_texture_source.insert(tr->path);
            }
        }
    }
    const assets::MeshTarget target;  // the renderer's default derivation (renderer/test_scene.cpp)
    // the chains of the worlds' plants: by mesh, the level counts its tables derive it with
    std::map<std::uint64_t, std::set<std::uint32_t>> plant_levels;
    for (const scene::DocumentEntry& d : p.documents()) {
        if (server || d.kind != "world" || !shipped(d, development)) continue;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string dir, why;
        if (!p.load_document(d.name, doc, issues, why) || doc.vegetation_table().empty()) continue;  // one that does not load is named where the build reads it
        vegetation::Table table;
        bool present = false;
        if (!p.scene_path(d.name, "", dir, why) || !vegetation::load_world_table(p, doc, dir, table, present, why)) {
            warnings.push_back("world " + d.name + " ships without its plants' levels: " + why);
            continue;
        }
        for (const std::uint64_t mesh : vegetation::drawn_meshes(table))
            if (const std::uint32_t levels = vegetation::mesh_levels(table, mesh); levels > 1) plant_levels[db.resolve_id(assets::AssetId{mesh}).value].insert(levels);
    }
    const audio::ClipPolicy clip_policy = audio::project_engine_desc(root).clips;
    std::map<std::string, core::Sha256, std::less<>> clip_keys;
    std::map<std::string, std::string, std::less<>> response_blobs;  // an impulse response's source to the blob it ships in its place
    std::set<std::string, std::less<>> clip_sources;
    audio::ClipHeaders clip_headers;
    std::map<std::string, std::size_t, std::less<>> item_by_key;
    struct PendingMaterialTextures { std::size_t material_item = 0; std::vector<renderer::DerivedTexturePlan> plans; std::string path; };
    std::vector<PendingMaterialTextures> material_textures;
    std::size_t materials_with_2d_textures = 0;
    std::size_t terrain_materials_with_textures = 0;
    struct PendingModelTextures { std::size_t model_item = 0; assets::AssetRecord record; std::vector<renderer::DerivedTexturePlan> plans; };
    std::vector<PendingModelTextures> model_textures;
    struct PendingTerrainTextures { std::size_t material_item = 0; renderer::TerrainMaterialPlan plan; };
    std::vector<PendingTerrainTextures> terrain_textures;
    struct PendingModelMap { std::size_t model_item = 0; std::string model, rel, image; assets::ModelTextureRole role{}; };
    std::vector<PendingModelMap> model_maps;  // a profile without block formats: the repacked maps, placed once every item exists
    // every clip document derived as the runtime derives it, so a built game's first bind compresses nothing
    std::map<std::string, std::string, std::less<>> clip_document_blobs;
    {
        std::vector<std::string> paths, files;
        for (std::size_t i = 0; i < db.records().size(); ++i) if (!excluded_asset[i] && db.records()[i].kind == assets::Kind::Document && db.records()[i].path.ends_with(".clip.json")) paths.push_back(db.records()[i].path);
        std::string cerr;
        const bool own_jobs = !paths.empty() && !jobs::started();
        if (own_jobs) jobs::start();
        const bool derived_all = paths.empty() || animation::derive_clip_documents(root, paths, files, cerr);
        if (own_jobs) jobs::stop();
        if (!derived_all) {
            error = "clip document does not derive: " + cerr;
            return false;
        }
        for (std::size_t k = 0; k < files.size(); ++k) clip_document_blobs.emplace(paths[k], relative_to(root, files[k]));
    }
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (excluded_asset[i]) continue;
        const assets::AssetRecord& r = db.records()[i];
        // Keep shader inputs in the assignment and encryption checks even when the player gets only their metadata.
        std::string ext(platform::extension(r.path));
        for (char& ch : ext) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
        if ((r.kind == assets::Kind::Source && ext != ".slang" && ext != ".hlsl" && !c.derived.renderer_shaders.contains("assets/" + r.path)) || model_buffers.contains(r.path)) continue;
        if (ext == ".impcap") continue;  // a capture ships as the impostor packed from it
        if (!server) warn_ui_text("assets/" + r.path, platform::join(root, "assets/" + r.path), warnings);
        // what the import read is in the shipped intermediate even when the source is not
        (void)bounds.keeps("assets/" + r.path);
        for (const std::string& dep : r.dependencies) (void)bounds.keeps("assets/" + dep);
        PackItem it;
        it.key = "asset:" + r.path;
        it.type = std::string(assets::kind_name(r.kind));
        it.folder = r.path;
        it.names = {r.path, r.id.str()};
        it.regions.assign(regions[i].begin(), regions[i].end());
        if (const assets::ManifestEntry* m = db.manifest().find(r.id))
            if (const Value* tags = m->settings.find("tags"); tags != nullptr && tags->type() == Type::Array) for (const Value& t : tags->as_array()) it.tags.push_back(t.as_string());
        if (r.kind == assets::Kind::Model) {
            if (!r.imported) {
                error = "model assets/" + r.path + " did not import" + (r.error.empty() ? std::string() : ": " + r.error);
                return false;
            }
            const std::string dir = relative_to(root, r.intermediate_dir);
            for (const std::string& f : r.intermediate_files) {
                it.files.push_back("cache/intermediate/" + r.id.str() + "/" + f);
                it.sources.push_back(dir + "/" + f);
            }
            // the LOD chains the renderer derives for the model and every mesh in it
            const Value* mesh_count = r.metadata.find("meshes");
            const bool has_meshes = mesh_count != nullptr && mesh_count->as_int() > 0;
            std::vector<assets::AssetId> meshes;
            if (has_meshes) meshes.push_back(r.id);
            for (const assets::SubAsset& s : r.subassets) if (s.name.starts_with("mesh:")) meshes.push_back(s.id);
            std::set<std::string> derived;
            const assets::KeepModels keep;
            assets::ModelHead head;
            const auto policy = server ? assets::HeadPolicy::Never : renderer::GroupHeads::policy(db, r.id.value);
            for (const assets::AssetId id : meshes) {
                std::vector<assets::MeshPrimitive> prims;
                core::Sha256 hash;
                std::string merr;
                if (!assets::load_model_primitives(db, id, prims, hash, merr)) {
                    error = "mesh assets/" + r.path + " does not derive: " + merr;
                    return false;
                }
                const bool force = policy == assets::HeadPolicy::Always && !head_choice.chosen.contains(id.value);
                std::vector<assets::MeshBlob> existing;
                const auto ship_chain = [&](const assets::MeshPrimitive& prim, const assets::MeshTarget& of, std::size_t& levels) {
                    assets::MeshBlob blob;
                    if (!assets::derive_mesh(db.derivations(), prim, hash, of, blob, merr)) {
                        error = "mesh assets/" + r.path + " (" + prim.name + ") does not derive: " + merr;
                        return false;
                    }
                    const std::string path = relative_to(root, db.derivations().path_of(assets::mesh_derivation_key(hash, prim.name, of)));
                    c.note_derivation(path, "mesh", "assets/" + r.path);
                    if (derived.insert(path).second && stats != nullptr) ++stats->meshes_derived;
                    levels = blob.lods.size();
                    if (force && &of == &target) existing.push_back(std::move(blob));
                    return true;
                };
                std::size_t levels = 0;
                // every primitive: a renderer draws each with its own material
                for (const assets::MeshPrimitive& prim : prims)
                    if (!ship_chain(prim, target, levels)) return false;
                if (force) head_choice.automatic(id.value, hash, std::move(existing));
                if (!server) {
                    if (auto selected = head_choice.chosen.extract(id.value); !selected.empty()) head.insert(std::move(selected));
                }
                // a plant draws its mesh's first primitive (vegetation/render.cpp)
                if (const auto plants = plant_levels.find(id.value); plants != plant_levels.end() && !prims.empty())
                    for (const std::uint32_t wanted : plants->second) {
                        if (!ship_chain(prims.front(), assets::MeshTarget::with_levels(wanted), levels)) return false;
                        if (levels < wanted) warnings.push_back("mesh assets/" + r.path + " (" + prims.front().name + ") derives " + std::to_string(levels) + " levels, a plant of a world draws " + std::to_string(wanted));
                    }
            }
            if (!server && has_meshes && !r.intermediate_files.empty()) {
                if (!head.empty()) c.heads.files[it.files.front()] = assets::write_head(head);
                else ++head_choice.omitted[policy == assets::HeadPolicy::Never ? "disabled_model" : "no_head_model"];
            }
            // model material maps: block profiles ship JAGETEX3 blobs in derived.json, the one form a built game reads (a CPU reader decodes
            // the blob's top mip); other profiles keep the repacked PNG maps beside the model's images
            if (pack_derived_textures) {
                std::vector<renderer::DerivedTexturePlan> mplans = renderer::model_material_texture_plans(db, r, texture_profile);
                if (!mplans.empty()) model_textures.push_back(PendingModelTextures{c.items.size(), r, std::move(mplans)});
            } else {
                for (assets::ModelTextureMap& map : assets::derive_model_textures(db, r, warnings))
                    model_maps.push_back(PendingModelMap{c.items.size(), r.path, relative_to(root, db.derivations().path_of(map.key)), std::move(map.image), map.role});
            }
            if (const auto reader = model_readers.find(r.path); reader != model_readers.end()) {
                std::vector<std::string> own{"assets/" + r.path};
                for (const std::string& dep : r.dependencies) if (model_buffers.contains(dep)) own.push_back("assets/" + dep);
                std::uint64_t bytes = 0;
                for (const std::string& f : own) {
                    platform::FileInfo fi;
                    if (platform::stat(platform::join(root, f), fi)) bytes += fi.size;
                    derived.insert(f);
                }
                if (stats != nullptr) stats->model_sources.push_back({r.path, reader->second, bytes});
            }
            // the animation system reads a model with skins or clips as its rig and its clips derived: its source and the buffers beside it stay behind
            const Value* skins = r.metadata.find("skins");
            const Value* clips = r.metadata.find("clips");
            if ((skins != nullptr && skins->as_int() > 0) || (clips != nullptr && clips->as_int() > 0)) {
                for (const std::string& f : assets::model_settings_files(r.path)) if (platform::exists(platform::join(db.assets_dir(), f))) derived.insert("assets/" + f);
                std::vector<std::string> clip_files;
                std::string cerr, rig_file;
                if (!animation::derive_model_clips(root, r.path, clip_files, cerr, &rig_file)) {
                    error = "clips of assets/" + r.path + " do not derive: " + cerr;
                    return false;
                }
                for (const std::string& f : clip_files) {
                    const std::string clip_rel = relative_to(root, f);
                    c.note_derivation(clip_rel, "model_clip", "assets/" + r.path);
                    derived.insert(clip_rel);
                }
                it.files.push_back(animation::model_rig_path(r.id.value));
                it.sources.push_back(relative_to(root, rig_file));
                c.note_derivation(it.files.back(), "model_clip", "assets/" + r.path);
            }
            it.files.insert(it.files.end(), derived.begin(), derived.end());
            it.sources.insert(it.sources.end(), derived.begin(), derived.end());
        } else {
            // a client's clip ships in the one form its load type plays: derived, so the player decodes and encodes nothing, or the Ogg itself (manual 30)
            bool ship_source = true;
            std::string derived_path;
            const assets::ManifestEntry* role_entry = r.kind == assets::Kind::Audio ? db.manifest().find(r.id) : nullptr;
            if (r.kind == assets::Kind::Audio && !server && assets::impulse_response_role(role_entry != nullptr ? &role_entry->settings : nullptr, r.path)) {
                // an impulse response ships its derived JAGEIR01 blob in place of its source, no clip (manual 30, "Convolution reverb")
                core::Sha256 ir_key;
                std::string ir_error;
                if (!assets::derive_impulse_response_file(db.derivations(), platform::join(root, "assets/" + r.path), role_entry != nullptr ? &role_entry->settings : nullptr, ir_key, ir_error)) {
                    error = "impulse response assets/" + r.path + " does not derive: " + ir_error;
                    return false;
                }
                derived_path = relative_to(root, db.derivations().path_of(ir_key));
                c.note_derivation(derived_path, "impulse_response", "assets/" + r.path);
                response_blobs.emplace("assets/" + r.path, derived_path);
                ship_source = false;
            } else if (r.kind == assets::Kind::Audio && !server) {
                const assets::ManifestEntry* me = role_entry;
                audio::ClipLoadType load = audio::ClipLoadType::DecompressOnLoad;
                std::string clip_error;
                audio::ClipPolicy policy = clip_policy;
                if (me != nullptr && !audio::clip_settings(me->settings, policy, load, clip_error)) { error = "assets/" + r.path + ": " + clip_error; return false; }
                auto& playback = clip_headers["assets/" + r.path];
                if (load != audio::ClipLoadType::DecompressOnLoad) {
                    if (!audio::check_source_clip(platform::join(root, "assets/" + r.path), clip_error, &playback)) { error = "audio assets/" + r.path + ": " + clip_error; return false; }
                    clip_sources.insert("assets/" + r.path);
                } else {
                    core::Sha256 clip_key;
                    if (!audio::derive_clip_file(platform::join(root, "assets/" + r.path), policy, db.derivations(), clip_key, clip_error, &playback)) {
                        error = "audio assets/" + r.path + " does not derive: " + clip_error;
                        return false;
                    }
                    if (stats != nullptr) ++stats->clips_derived;
                    clip_keys.emplace("assets/" + r.path, clip_key);
                    derived_path = relative_to(root, db.derivations().path_of(clip_key));
                    c.note_derivation(derived_path, "audio", "assets/" + r.path);
                    ship_source = false;
                    if (const Value* k = me != nullptr ? me->settings.find("keep_source") : nullptr; k != nullptr) {
                        if (k->type() != Type::Bool) { error = "assets/" + r.path + ": keep_source is not a boolean"; return false; }
                        ship_source = k->as_bool();
                    }
                }
            }
            if (ship_source) {
                it.files.push_back("assets/" + r.path);
                it.sources.push_back("assets/" + r.path);
            }
            if (!derived_path.empty()) {
                it.files.push_back(derived_path);
                it.sources.push_back(derived_path);
            }
            if (const auto blob = clip_document_blobs.find(r.path); blob != clip_document_blobs.end()) {
                it.files.push_back(blob->second);
                it.sources.push_back(blob->second);
            }
            if (!server && r.kind == assets::Kind::Document && r.path.ends_with(".material.json")) {
                std::set<std::string> unresolved_refs;
                if (pack_derived_textures) {
                    renderer::MaterialTexturePlanDiagnostics diag;
                    std::vector<renderer::DerivedTexturePlan> plans = renderer::material_asset_texture_plans(db, r.path, texture_profile, &diag);
                    if (diag.texture_references > 0) ++materials_with_2d_textures;
                    for (std::string& ref : diag.unresolved) unresolved_refs.insert(std::move(ref));
                    if (!plans.empty()) material_textures.push_back(PendingMaterialTextures{c.items.size(), std::move(plans), r.path});
                }
                renderer::TerrainMaterialPlan tplan;
                renderer::MaterialTexturePlanDiagnostics tdiag;
                std::string terr;
                if (renderer::plan_terrain_material_arrays(db, r.path, tplan, terr, &tdiag)) {
                    if (tdiag.texture_references > 0) ++terrain_materials_with_textures;
                    for (std::string& ref : tdiag.unresolved) unresolved_refs.insert(std::move(ref));
                    terrain_textures.push_back(PendingTerrainTextures{c.items.size(), std::move(tplan)});
                } else if (!terr.empty()) {
                    error = "terrain material assets/" + r.path + ": " + terr;
                    return false;
                }
                for (const std::string& ref : unresolved_refs)
                    warnings.push_back("material assets/" + r.path + ": texture reference \"" + ref + "\" did not resolve for derivation");
            }
        }
        c.records.push_back(record_json(r, root));
        item_by_key[it.key] = c.items.size();
        c.items.push_back(std::move(it));
    }
    // a content-keyed blob ships once, with its first owner; another owner is checked against that owner's pack (manual 28)
    std::map<std::string, std::size_t, std::less<>> blob_owner;
    const auto claim = [&](const std::string& blob, std::size_t owner, bool record) {
        const auto [at, fresh] = blob_owner.emplace(blob, owner);
        if (!fresh && at->second != owner && record) c.derived.shared.push_back({blob, c.items[at->second].key, c.items[owner].key});
        return fresh;
    };
    // the item of the file a derived blob reads: the record of the reference's canonical path, else the build fails naming both
    const auto source_item = [&](const std::string& file, const std::string& consumer, std::size_t& item) {
        if (const auto it = item_by_key.find("asset:" + file); it != item_by_key.end()) { item = it->second; return true; }
        error = consumer + " reads assets/" + file + ", which matches no item of the build by its path: name the file by its own path";
        return false;
    };
    // a model texture's blob follows its external image, else the model; a metallic-roughness map carries the model's factors too
    const auto model_image_owner = [&](const std::string& model, assets::ModelTextureRole role, std::string image, std::size_t& owner, bool record) {
        if (!source_item(db.canonical_path(model), "the model texture of assets/" + model, owner)) return false;
        if (role == assets::ModelTextureRole::MetallicRoughness)
            if (const std::size_t at = image.rfind('@'); at != std::string::npos) image.resize(at);
        if (image.empty() || image.starts_with("embedded:")) return true;
        const std::size_t model_item = owner;
        const std::string what = "the " + std::string(assets::model_texture_role_name(role)) + " map of assets/" + model + " (image " + image + ")";
        // the file the import resolved the recorded name to: beside the model, its texture folders, <model>.fbm/ or by name in assets/
        if (!source_item(db.canonical_path(assets::model_image_file(db, model, image)), what, owner)) return false;
        if (record && role == assets::ModelTextureRole::MetallicRoughness && owner != model_item)
            c.derived.carried.push_back({"the metallic-roughness map of assets/" + model, c.items[owner].key, c.items[model_item].key});
        return true;
    };
    for (const PendingModelMap& mm : model_maps) {
        std::size_t owner = mm.model_item;
        if (!model_image_owner(mm.model, mm.role, mm.image, owner, true)) return false;
        c.note_derivation(mm.rel, "model_texture", "assets/" + mm.model);
        if (!mm.image.empty() && !mm.image.starts_with("embedded:")) {
            std::string img = mm.image;
            if (mm.role == assets::ModelTextureRole::MetallicRoughness)
                if (const std::size_t at = img.rfind('@'); at != std::string::npos) img.resize(at);
            if (!img.empty() && !img.starts_with("embedded:"))
                c.note_derivation(mm.rel, "model_texture", "assets/" + db.canonical_path(assets::model_image_file(db, mm.model, img)));
        }
        if (!claim(mm.rel, owner, true)) continue;
        c.items[owner].files.push_back(mm.rel);
        c.items[owner].sources.push_back(mm.rel);
    }
    if (!server) {
        const auto lower = [](std::string text) {
            for (char& ch : text) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
            return text;
        };
        // what a client compiles a shader graph with: its sub-graphs and custom function files, transitively, as codegen reads them
        for (std::size_t i = 0; i < db.records().size(); ++i) {
            if (excluded_asset[i]) continue;
            const assets::AssetRecord& r = db.records()[i];
            if (!lower(r.path).ends_with(".shadergraph.json")) continue;
            std::vector<std::string> pending{r.path};
            std::set<std::string> seen{r.path};
            const std::string dir(platform::parent_path(r.path));  // a sub-graph's references are the top graph's, below its folder
            while (!pending.empty()) {
                const std::string at = std::move(pending.back());
                pending.pop_back();
                shadergraph::Graph g;
                std::string gerr;
                if (!shadergraph::load_graph(db.checked_file(at), g, gerr)) continue;
                for (const shadergraph::Node& n : g.nodes) {
                    const bool sub = n.kind == "SubGraph";
                    const std::string ref = sub ? n.setting("subgraph") : n.kind == "CustomFunction" && n.setting("source_type", "string") == "file" ? n.setting("file") : std::string();
                    if (ref.empty()) continue;
                    std::string read;
                    if (ref.starts_with("guid:")) {
                        const assets::ManifestEntry* e = db.manifest().find(assets::AssetId::parse(ref.substr(5)));
                        if (e == nullptr) e = db.manifest().find_legacy(ref.substr(5));
                        if (e != nullptr) read = e->path;
                    } else read = db.canonical_path(dir.empty() ? ref : dir + "/" + ref);
                    if (read.empty() || !seen.insert(read).second) continue;
                    c.derived.shader_reads.emplace_back("asset:" + read, "asset:" + r.path);
                    if (sub) pending.push_back(read);
                }
            }
        }
        // a font's glyph set is one per font bytes, which every pack holding those bytes shares
        for (std::size_t i = 0; i < db.records().size(); ++i) {
            if (excluded_asset[i]) continue;
            const assets::AssetRecord& r = db.records()[i];
            if (r.kind != assets::Kind::Font) continue;
            std::vector<std::uint8_t> bytes;
            if (platform::read_file(db.checked_file(r.path), bytes)) c.derived.fonts.emplace_back("asset:" + r.path, core::sha256(bytes).hex());
        }
    }
    // a table left from an earlier build that had clips goes with them
    if (clip_keys.empty() && clip_sources.empty()) (void)platform::remove_file(platform::join(root, audio::kClipTablePath));
    if (!clip_keys.empty() || !clip_sources.empty()) {
        const std::string table = platform::join(root, audio::kClipTablePath);
        if (!platform::create_directories(std::string(platform::parent_path(table))) || !platform::write_text(table, audio::clip_table_json(clip_policy, clip_keys, clip_sources, clip_headers))) {
            error = "cannot write the clip table " + table;
            return false;
        }
        PackItem it;
        it.key = "file:" + std::string(audio::kClipTablePath);
        it.type = "project";
        it.folder = std::string(audio::kClipTablePath);
        it.names = {it.folder};
        it.files = {it.folder};
        it.sources = {it.folder};
        c.items.push_back(std::move(it));
    }
    // a client's spoken lines: per language the cues and mouth shapes of every line with a clip
    if (!server) {
        std::vector<std::string> folders;
        for (const std::string& f : localization)
            if (f == "source.json" || (f.ends_with("/source.json") && std::count(f.begin(), f.end(), '/') == 1)) folders.push_back(f == "source.json" ? "localization" : "localization/" + f.substr(0, f.size() - 12));
        std::sort(folders.begin(), folders.end());
        audio::SpeechTables speech;
        if (!audio::write_speech_tables(root, folders, db.derivations(), speech, error)) return false;
        for (std::string& issue : speech.issues) warnings.push_back(std::move(issue));
        for (const std::string& table : speech.files) {
            PackItem it;
            it.key = "file:" + table;
            it.type = "project";
            it.folder = table;
            it.names = {it.folder};
            it.files = {it.folder};
            it.sources = {it.folder};
            c.items.push_back(std::move(it));
        }
    }
    // a client's impulse response table: each response's source to the blob that ships in its place
    if (response_blobs.empty()) (void)platform::remove_file(platform::join(root, audio::kImpulseResponseTablePath));
    if (!response_blobs.empty()) {
        Object responses;
        for (const auto& [source, blob] : response_blobs) responses.emplace_back(source, Value(blob));
        Object doc;
        doc.emplace_back("format", Value("jage-impulse-responses"));
        doc.emplace_back("version", Value(static_cast<std::int64_t>(1)));
        doc.emplace_back("responses", Value(std::move(responses)));
        const std::string table = platform::join(root, audio::kImpulseResponseTablePath);
        if (!platform::create_directories(std::string(platform::parent_path(table))) || !platform::write_text(table, core::json::write(Value(std::move(doc))))) {
            error = "cannot write the impulse response table " + table;
            return false;
        }
        PackItem it;
        it.key = "file:" + std::string(audio::kImpulseResponseTablePath);
        it.type = "project";
        it.folder = std::string(audio::kImpulseResponseTablePath);
        it.names = {it.folder};
        it.files = {it.folder};
        it.sources = {it.folder};
        c.items.push_back(std::move(it));
    }
    // a client's texture table: the profile its blobs were derived for, every derived texture's keys and whether its source ships
    if (!server) {
        TexturesByPathPolicy by_path_policy;
        std::string by_path_source;
        if (!resolve_textures_by_path_policy(p, build_profile, textures_by_path_cli, by_path_policy, by_path_source, error)) return false;
        TexturesByPathScan by_path_scan;
        std::string by_path_finding;
        if (by_path_policy.mode == TexturesByPathMode::Auto) {
            by_path_scan = scan_textures_by_path(root, p, db, c.left_out, extra_assemblies, extra_modules);
            by_path_finding = by_path_scan.finding;
        } else if (by_path_policy.mode == TexturesByPathMode::Folders) {
            std::string joined;
            for (const std::string& f : by_path_policy.folders) joined += (joined.empty() ? "" : ", ") + f;
            by_path_finding = by_path_source + ": [" + joined + "]";
        } else {
            by_path_finding = by_path_source + ": " + std::string(textures_by_path_mode_name(by_path_policy.mode));
        }
        if (stats != nullptr) {
            stats->by_path_mode = std::string(textures_by_path_mode_name(by_path_policy.mode));
            stats->by_path_finding = by_path_finding;
        }
        const std::vector<PendingMaterialTextures> base_materials = material_textures;
        const std::vector<PendingModelTextures> base_models = model_textures;
        std::set<std::string> primary_stripped;
        std::map<std::uint64_t, core::Sha256> stripped_model_hashes;  // the first pass strips embedded images; every pass keys impostors on the stripped models
        std::set<std::string> sprite_stripped;  // the atlas members whose source the first pass strips
        std::set<std::string, std::less<>> shared_sprite_files;  // format-neutral sprite blobs queued once into jage.sprites across mobile formats
        // one profile's table and blobs: the first also decides which sources ship, the others derive the same textures in their own formats
        renderer::ImpostorCaptureDevice capture_device;  // opened for the first capture the project lacks
        bool captures_written = false;
        auto derive_profile = [&](std::string_view prof, const std::string& table_rel, const std::string& sprite_table_rel, std::vector<Collected::TexturePackFile>* pack_files, bool primary) -> bool {
            std::vector<PendingMaterialTextures> mats = base_materials;
            std::vector<PendingModelTextures> models = base_models;
            if (!primary) {
                for (PendingMaterialTextures& pm : mats) pm.plans = renderer::material_asset_texture_plans(db, pm.path, prof);
                for (PendingModelTextures& pm : models) pm.plans = renderer::model_material_texture_plans(db, pm.record, prof);
            }
            auto place = [&](std::size_t item, const std::string& rel, Compression compression = Compression::None) {
                if (pack_files != nullptr) {
                    pack_files->push_back({rel, c.items[item].key, compression});
                    return;
                }
                c.items[item].files.push_back(rel);
                c.items[item].sources.push_back(rel);
            };
            assets::TextureTable table;
            table.profile = std::string(prof);
            if (!mats.empty() || !models.empty() || !terrain_textures.empty()) {
                // what keeps a material texture's source beyond the scan: keep_source in its settings, a build.loose folder above it
                std::vector<std::string> loose;
                if (const Value* b = p.settings().find("build"); b != nullptr && b->type() == Type::Object)
                    if (const Value* l = b->find("loose"); l != nullptr && l->type() == Type::Array)
                        for (const Value& x : l->as_array()) if (x.type() == Type::String) loose.push_back(platform::normalize(x.as_string()));
                auto keeps_source = [&](const std::string& asset_path, std::string& why) {
                    if (keep_texture_source.contains(asset_path)) return true;
                    if (const assets::ManifestEntry* me = db.manifest().find_path(asset_path))
                        if (const Value* k = me->settings.find("keep_source"); k != nullptr) {
                            if (k->type() != Type::Bool) { why = "assets/" + asset_path + ": keep_source is not a boolean"; return true; }
                            if (k->as_bool()) return true;
                        }
                    const std::string full = "assets/" + asset_path;
                    for (const std::string& l : loose) if (full == l || full.starts_with(l + "/")) return true;
                    return false;
                };
                std::vector<renderer::DerivedTexturePlan> all_plans;
                std::set<std::string> seen_keys;
                for (const PendingMaterialTextures& pm : mats)
                    for (const renderer::DerivedTexturePlan& plan : pm.plans) {
                        if (seen_keys.insert(plan.key.hex()).second) all_plans.push_back(plan);
                        table.textures[plan.asset_path].keys.push_back(plan.key);
                    }
                std::uint64_t model_cached = 0, model_to_derive = 0;
                std::set<std::string> seen_model_keys;
                for (const PendingModelTextures& pm : models) {
                    for (const renderer::DerivedTexturePlan& plan : pm.plans) {
                        const std::string slot = std::string(assets::model_texture_role_name(plan.model_role)) + ":" + plan.model_image;
                        table.model_textures[plan.asset_path][slot] = plan.key;
                        const std::string hex = plan.key.hex();
                        if (seen_model_keys.insert(hex).second) {
                            if (db.derivations().has(plan.key)) ++model_cached;
                            else ++model_to_derive;
                        }
                        if (seen_keys.insert(hex).second) all_plans.push_back(plan);
                    }
                }
                std::map<std::string, std::set<std::string>, std::less<>> mat_forms_by_path;
                for (const PendingMaterialTextures& pm : mats)
                    for (const renderer::DerivedTexturePlan& plan : pm.plans)
                        mat_forms_by_path[plan.asset_path].insert(describe_texture_plan_form(plan));
                // a texture only materials read ships without its source; an extra by-path blob ships only when needed by policy/scan
                struct PendingByPath { std::string asset_path; core::Sha256 key; std::size_t report_idx = 0; };
                std::vector<PendingByPath> by_path_only;
                std::vector<BuildResult::ByPathTextureReport> by_path_reports;
                for (auto& [asset_path, entry] : table.textures) {
                    std::string why;
                    const bool keep = keeps_source(asset_path, why);
                    if (!why.empty()) { error = why; return false; }
                    if (keep) continue;
                    renderer::MaterialTextureImport imp;
                    if (const assets::ManifestEntry* me = db.manifest().find_path(asset_path)) (void)renderer::texture_import_from_settings(assets::texture_effective_settings(&me->settings), imp);
                    const bool srgb = imp.srgb >= 0 ? imp.srgb == 1 : true;
                    renderer::DerivedTexturePlan own;
                    const renderer::TextureBinding bind = renderer::texture_binding(imp.normal_map ? assets::TextureRole::Normal : imp.role, true);
                    if (!renderer::plan_derived_texture(db, asset_path, bind.role, srgb, own, bind.rgb_normal, prof)) continue;
                    entry.source = false;
                    const bool already_in_material = std::find(entry.keys.begin(), entry.keys.end(), own.key) != entry.keys.end();
                    if (already_in_material) {
                        entry.by_path = own.key;
                        entry.has_by_path = true;
                        continue;
                    }
                    bool ship_extra = false;
                    std::string kept_by;
                    switch (by_path_policy.mode) {
                        case TexturesByPathMode::All:
                            ship_extra = true;
                            kept_by = by_path_source + " = \"all\"";
                            break;
                        case TexturesByPathMode::None:
                            ship_extra = false;
                            break;
                        case TexturesByPathMode::Folders: {
                            std::string matched;
                            if (textures_by_path_folder_match(by_path_policy, asset_path, matched)) {
                                ship_extra = true;
                                kept_by = by_path_source + " folder \"" + matched + "\"";
                            }
                            break;
                        }
                        case TexturesByPathMode::Auto:
                            if (by_path_scan.keeps_all()) {
                                ship_extra = true;
                                kept_by = by_path_scan.finding;
                            } else if (const auto lit = by_path_scan.literal_textures.find(asset_path); lit != by_path_scan.literal_textures.end()) {
                                ship_extra = true;
                                kept_by = lit->second;
                            }
                            break;
                    }
                    BuildResult::ByPathTextureReport rep;
                    rep.path = asset_path;
                    if (const auto fit = mat_forms_by_path.find(asset_path); fit != mat_forms_by_path.end())
                        for (const std::string& fm : fit->second) rep.material_forms += (rep.material_forms.empty() ? "" : "; ") + fm;
                    rep.import_form = describe_texture_plan_form(own);
                    rep.shipped = ship_extra;
                    rep.kept_by = kept_by;
                    const std::size_t report_idx = by_path_reports.size();
                    by_path_reports.push_back(std::move(rep));
                    if (!ship_extra) {
                        entry.has_by_path = false;
                        continue;
                    }
                    entry.by_path = own.key;
                    entry.has_by_path = true;
                    entry.keys.push_back(own.key);
                    if (seen_keys.insert(own.key.hex()).second) {
                        by_path_only.push_back({asset_path, own.key, report_idx});
                        all_plans.push_back(own);
                        mats.push_back(PendingMaterialTextures{mats.front().material_item, {own}, asset_path});
                    }
                }
                // derive every material, model and TerrainLit texture once on jobs; any failure fails the build naming the texture
                const renderer::PrederiveResult pre = renderer::prederive_textures(db.derivations(), all_plans);
                if (pre.failed > 0) {
                    error = "material texture derivation failed: " + (pre.errors.empty() ? std::string("derivation failed") : pre.errors.front());
                    return false;
                }
                std::vector<renderer::TerrainSlicePlan> all_terrain_slices;
                std::set<std::string> seen_terrain_keys;
                std::uint64_t terrain_cached = 0, terrain_to_derive = 0;
                for (const PendingTerrainTextures& pt : terrain_textures) {
                    for (const renderer::TerrainArrayPlan& ap : pt.plan.arrays) {
                        if (pack_derived_textures && ap.kind == "holes") continue;  // desktop/low packs _TerrainHolesTexture in table.textures
                        assets::TerrainArrayEntry te;
                        te.width = ap.width;
                        te.height = ap.height;
                        te.format = ap.format;
                        for (const renderer::TerrainSlicePlan& sp : ap.slices) {
                            te.keys.push_back(sp.key);
                            const std::string hex = sp.key.hex();
                            if (seen_terrain_keys.insert(hex).second) {
                                if (db.derivations().has(sp.key)) ++terrain_cached;
                                else ++terrain_to_derive;
                                all_terrain_slices.push_back(sp);
                            }
                            seen_keys.insert(hex);
                        }
                        table.terrain_arrays[pt.plan.material_path][ap.kind] = std::move(te);
                    }
                }
                if (!all_terrain_slices.empty()) {
                    const renderer::PrederiveResult tpre = renderer::prederive_terrain_slices(db.derivations(), all_terrain_slices);
                    if (tpre.failed > 0) {
                        error = "terrain texture derivation failed: " + (tpre.errors.empty() ? std::string("derivation failed") : tpre.errors.front());
                        return false;
                    }
                }
                if (stats != nullptr && primary) {
                    stats->by_path_mode = std::string(textures_by_path_mode_name(by_path_policy.mode));
                    stats->by_path_finding = by_path_finding;
                    stats->by_path_blobs = by_path_only.size();
                    for (const PendingByPath& pb : by_path_only) {
                        platform::FileInfo info;
                        if (platform::stat(db.derivations().path_of(pb.key), info)) {
                            stats->by_path_bytes += info.size;
                            stats->by_path_save_bytes += info.size;
                            by_path_reports[pb.report_idx].bytes = info.size;
                        }
                    }
                    stats->by_path_textures = std::move(by_path_reports);
                    stats->texture_blobs = seen_keys.size();
                    stats->model_textures_derived = model_to_derive;
                    stats->model_textures_cached = model_cached;
                    stats->terrain_textures_derived += terrain_to_derive;
                    stats->terrain_textures_cached += terrain_cached;
                }
                for (const PendingMaterialTextures& pm : mats) {
                    for (const renderer::DerivedTexturePlan& plan : pm.plans) {
                        if (!db.derivations().has(plan.key)) {
                            error = "material texture derivation missing for " + plan.asset_path;
                            return false;
                        }
                        const std::string rel = relative_to(root, db.derivations().path_of(plan.key));
                        std::size_t owner = 0;
                        if (plan.is_model_texture ? !model_image_owner(plan.asset_path, plan.model_role, plan.model_image, owner, primary)
                                                  : !source_item(plan.asset_path, "the texture " + plan.reference + " of assets/" + pm.path, owner))
                            return false;
                        c.note_derivation(rel, "texture", "assets/" + plan.asset_path);
                        if (claim(rel, owner, primary)) place(owner, rel);
                    }
                }
                std::set<std::string> derived_terrain_sources;
                for (const PendingTerrainTextures& pt : terrain_textures) {
                    if (!primary) break;
                    for (const renderer::TerrainArrayPlan& ap : pt.plan.arrays) {
                        if (pack_derived_textures && ap.kind == "holes") continue;
                        for (const renderer::TerrainSlicePlan& sp : ap.slices) {
                            if (!db.derivations().has(sp.key)) {
                                error = "terrain texture derivation missing for " + sp.material_path + "#" + sp.array_kind;
                                return false;
                            }
                            const std::string rel = relative_to(root, db.derivations().path_of(sp.key));
                            // a slice follows the layer texture whose pixels it holds, a solid one (no texture, or a missing file) its material
                            std::size_t owner = pt.material_item;
                            if (!sp.is_solid && !source_item(sp.asset_path, "the " + sp.array_kind + " slice " + std::to_string(sp.slice_index) + " of terrain material assets/" + sp.material_path + " (texture " + sp.reference + ")", owner))
                                return false;
                            c.note_derivation(rel, "texture", sp.is_solid ? ("assets/" + sp.material_path) : ("assets/" + sp.asset_path));
                            if (!claim(rel, owner, primary)) continue;
                            c.items[owner].files.push_back(rel);
                            c.items[owner].sources.push_back(rel);
                        }
                    }
                    for (const std::string& spath : pt.plan.source_paths) derived_terrain_sources.insert(spath);
                }
                for (const std::string& tsrc : derived_terrain_sources) {
                    if (!primary || table.textures.contains(tsrc)) continue;
                    std::string why;
                    const bool keep = keeps_source(tsrc, why);
                    if (!why.empty()) { error = why; return false; }
                    if (keep) continue;
                    const auto tit = item_by_key.find("asset:" + tsrc);
                    if (tit == item_by_key.end()) continue;
                    PackItem& owner = c.items[tit->second];
                    const std::string src_entry = "assets/" + tsrc;
                    for (std::size_t k = 0; k < owner.files.size();) {
                        if (owner.files[k] == src_entry) {
                            owner.files.erase(owner.files.begin() + static_cast<std::ptrdiff_t>(k));
                            owner.sources.erase(owner.sources.begin() + static_cast<std::ptrdiff_t>(k));
                        } else {
                            ++k;
                        }
                    }
                }
                std::set<std::string> derived_external_model_images;
                for (const PendingModelTextures& pm : models) {
                    PackItem& owner = c.items[pm.model_item];
                    std::set<std::string> derived_embedded;
                    for (const renderer::DerivedTexturePlan& plan : pm.plans) {
                        if (!db.derivations().has(plan.key)) {
                            error = "model texture derivation missing for " + plan.reference;
                            return false;
                        }
                        const std::string rel = relative_to(root, db.derivations().path_of(plan.key));
                        std::string img_src = plan.model_image;
                        if (plan.model_role == assets::ModelTextureRole::MetallicRoughness)
                            if (const std::size_t at = img_src.rfind('@'); at != std::string::npos) img_src.resize(at);
                        if (img_src.starts_with("embedded:")) derived_embedded.insert(img_src);
                        else if (!img_src.empty()) derived_external_model_images.insert(db.canonical_path(assets::model_image_file(db, pm.record.path, img_src)));
                        std::size_t map_owner = pm.model_item;
                        if (!model_image_owner(pm.record.path, plan.model_role, plan.model_image, map_owner, primary)) return false;
                        c.note_derivation(rel, "texture", "assets/" + pm.record.path);
                        if (!img_src.empty() && !img_src.starts_with("embedded:"))
                            c.note_derivation(rel, "texture", "assets/" + db.canonical_path(assets::model_image_file(db, pm.record.path, img_src)));
                        if (claim(rel, map_owner, primary)) place(map_owner, rel);
                    }
                    if (primary && !derived_embedded.empty() && !pm.record.intermediate_files.empty()) {
                        core::Sha256 stripped_key;
                        std::uint64_t stripped_bytes = 0;
                        std::string serr;
                        if (assets::strip_model_embedded_images(db, pm.record, derived_embedded, stripped_key, stripped_bytes, serr) && stripped_bytes > 0) {
                            const std::string target_virtual = "cache/intermediate/" + pm.record.id.str() + "/" + pm.record.intermediate_files[0];
                            const std::string stripped_full = db.derivations().path_of(stripped_key);
                            const std::string stripped_rel = relative_to(root, stripped_full);
                            for (std::size_t k = 0; k < owner.files.size(); ++k) {
                                if (owner.files[k] == target_virtual) { owner.sources[k] = stripped_rel; break; }
                            }
                            if (std::vector<std::uint8_t> sbytes; platform::read_file(stripped_full, sbytes)) {
                                const core::Sha256 shash = core::sha256(sbytes);
                                stripped_model_hashes[pm.record.id.value] = shash;
                                for (const assets::SubAsset& s : pm.record.subassets) stripped_model_hashes[s.id.value] = shash;
                            }
                            if (stats != nullptr) stats->model_images_stripped_bytes += stripped_bytes;
                        }
                    }
                }
                // strip external glTF images whose only consumer was a derived model map
                for (const std::string& ext_path : derived_external_model_images) {
                    if (!primary || table.textures.contains(ext_path)) continue;
                    std::string why;
                    const bool keep = keeps_source(ext_path, why);
                    if (!why.empty()) { error = why; return false; }
                    if (keep) continue;
                    const auto tit = item_by_key.find("asset:" + ext_path);
                    if (tit == item_by_key.end()) continue;
                    PackItem& owner = c.items[tit->second];
                    const std::string src_entry = "assets/" + ext_path;
                    for (std::size_t k = 0; k < owner.files.size();) {
                        if (owner.files[k] == src_entry) {
                            owner.files.erase(owner.files.begin() + static_cast<std::ptrdiff_t>(k));
                            owner.sources.erase(owner.sources.begin() + static_cast<std::ptrdiff_t>(k));
                        } else {
                            ++k;
                        }
                    }
                }
                for (const auto& [asset_path, entry] : table.textures) {
                    if (!primary) {
                        if (entry.source == primary_stripped.contains(asset_path)) {
                            error = "assets/" + asset_path + " ships " + (entry.source ? "with" : "without") + " its source for " + std::string(prof) + " but not for the first texture format: set keep_source in its settings";
                            return false;
                        }
                        continue;
                    }
                    if (entry.source) {
                        keep_texture_source.insert(asset_path);
                        continue;
                    }
                    primary_stripped.insert(asset_path);
                    const auto tit = item_by_key.find("asset:" + asset_path);
                    if (tit == item_by_key.end()) continue;
                    PackItem& owner = c.items[tit->second];
                    const std::string src_entry = "assets/" + asset_path;
                    for (std::size_t k = 0; k < owner.files.size();) {
                        if (owner.files[k] == src_entry) {
                            owner.files.erase(owner.files.begin() + static_cast<std::ptrdiff_t>(k));
                            owner.sources.erase(owner.sources.begin() + static_cast<std::ptrdiff_t>(k));
                        } else {
                            ++k;
                        }
                    }
                }
            }
            for (const std::string& stripped : primary_stripped)
                if (!primary && !table.textures.contains(stripped)) { error = "assets/" + stripped + " ships without its source but is not derived for " + std::string(prof) + ": set keep_source in its settings"; return false; }
            if (primary) {
                std::vector<std::string> loose;
                if (const Value* b = p.settings().find("build"); b != nullptr && b->type() == Type::Object)
                    if (const Value* l = b->find("loose"); l != nullptr && l->type() == Type::Array)
                        for (const Value& x : l->as_array()) if (x.type() == Type::String) loose.push_back(platform::normalize(x.as_string()));
                for (std::size_t i = 0; i < db.records().size(); ++i) {
                    if (excluded_asset[i]) continue;
                    const assets::AssetRecord& r = db.records()[i];
                    if (r.kind != assets::Kind::Texture) continue;
                    if (const assets::ManifestEntry* me = db.manifest().find_path(r.path))
                        if (const Value* k = me->settings.find("keep_source"); k != nullptr && k->type() == Type::Bool && k->as_bool()) keep_texture_source.insert(r.path);
                    const std::string full = "assets/" + r.path;
                    for (const std::string& l : loose) if (full == l || full.starts_with(l + "/")) keep_texture_source.insert(r.path);
                }
                c.keep_texture_source = std::move(keep_texture_source);
            }
            // the sprite stage before the texture table, which lists the atlas members it strips: every pass derives the atlases and
            // loose sprite textures for its profile into its texture pack (or the sprite pack) and writes its sprite table, a project item
            detail::SpriteStageOutput sprites;
            if (!detail::sprite_stage(db, prof, sprites, error, excluded_paths.empty() ? nullptr : &excluded_paths)) return false;
            if (primary) warnings.insert(warnings.end(), sprites.warnings.begin(), sprites.warnings.end());
            if (!sprites.empty()) {
                std::uint64_t shipped = 0;
                std::vector<renderer::DerivedTexturePlan> member_plans;
                struct MemberBlob { std::size_t item = 0; core::Sha256 key; bool format_neutral = false; };
                std::vector<MemberBlob> member_blobs;  // each stripped member's pack item, by-path blob and format-neutrality
                if (primary) c.derived.atlas_of = sprites.members;
                for (const auto& in_atlas : sprites.members) {
                    const std::string& member = in_atlas.first;
                    const auto named = table.textures.find(member);
                    const auto tit = item_by_key.find("asset:" + member);
                    if (primary) {
                        // a loose sprite's texture, a material, a UI reader or keep_source keeps the source; otherwise only its atlas ships
                        if (c.keep_texture_source.contains(member) || (named != table.textures.end() && named->second.source)) { ++shipped; continue; }
                        if (tit == item_by_key.end()) continue;
                    } else if (!sprite_stripped.contains(member)) {
                        continue;  // the first pass decided: a member it stripped is listed stripped here too, with this profile's by-path blob
                    }
                    // as a material-only texture: a load by id or path binds the derivation of its own import settings
                    if (named == table.textures.end()) {
                        renderer::MaterialTextureImport imp;
                        if (const assets::ManifestEntry* me = db.manifest().find_path(member)) (void)renderer::texture_import_from_settings(assets::texture_effective_settings(&me->settings), imp);
                        const renderer::TextureBinding bind = renderer::texture_binding(imp.normal_map ? assets::TextureRole::Normal : imp.role, true);
                        renderer::DerivedTexturePlan own;
                        if (!renderer::plan_derived_texture(db, member, bind.role, imp.srgb >= 0 ? imp.srgb == 1 : true, own, bind.rgb_normal, prof)) { ++shipped; continue; }
                        assets::TextureTableEntry& entry = table.textures[member];
                        entry.source = false;
                        entry.keys = {own.key};
                        entry.by_path = own.key;
                        entry.has_by_path = true;
                        member_plans.push_back(own);
                        member_blobs.push_back({tit->second, own.key, !rhi::format_is_compressed(own.target.format)});
                    }
                    if (!primary) continue;
                    sprite_stripped.insert(member);
                    PackItem& owner = c.items[tit->second];
                    const std::string src_entry = "assets/" + member;
                    for (std::size_t k = 0; k < owner.files.size();) {
                        if (owner.files[k] == src_entry) {
                            owner.files.erase(owner.files.begin() + static_cast<std::ptrdiff_t>(k));
                            owner.sources.erase(owner.sources.begin() + static_cast<std::ptrdiff_t>(k));
                        } else {
                            ++k;
                        }
                    }
                }
                const renderer::PrederiveResult member_derived = renderer::prederive_textures(db.derivations(), member_plans);
                if (member_derived.failed > 0) {
                    error = "sprite atlas member texture derivation failed: " + (member_derived.errors.empty() ? std::string("derivation failed") : member_derived.errors.front());
                    return false;
                }
                for (const MemberBlob& mb : member_blobs) {
                    const std::string full = db.derivations().path_of(mb.key);
                    const std::string rel = relative_to(root, full);
                    const PackItem& owner = c.items[mb.item];
                    c.note_derivation(rel, "texture", "assets/" + owner.folder);
                    const bool placed = pack_files != nullptr ? std::ranges::any_of(*pack_files, [&](const Collected::TexturePackFile& f) { return f.path == rel; })
                                                              : std::find(owner.files.begin(), owner.files.end(), rel) != owner.files.end();
                    if (!placed) {
                        if (pack_files != nullptr && mb.format_neutral) {
                            if (shared_sprite_files.insert(rel).second) {
                                std::vector<std::uint8_t> bytes;
                                if (!db.derivations().read(mb.key, bytes)) { error = "sprite member derivation " + rel + " is not in the cache"; return false; }
                                c.sprite_blobs.push_back({rel, owner.key, std::move(bytes)});
                            }
                        } else {
                            place(mb.item, rel, Compression::Deflate);
                        }
                    }
                    platform::FileInfo info;
                    if (stats != nullptr && primary && platform::stat(full, info)) stats->by_path_bytes += info.size;
                }
                if (stats != nullptr && primary) stats->by_path_blobs += member_blobs.size();
                const std::string sprite_file = platform::join(root, sprite_table_rel);
                if (!platform::create_directories(std::string(platform::parent_path(sprite_file))) || !platform::write_text(sprite_file, assets::sprite_build_table_json(sprites.table))) {
                    error = "cannot write the sprite table " + sprite_file;
                    return false;
                }
                PackItem st;
                st.key = "file:" + sprite_table_rel;
                st.type = "project";
                st.folder = sprite_table_rel;
                st.names = {st.folder};
                st.files = {st.folder};
                st.sources = {st.folder};
                c.items.push_back(std::move(st));
                if (stats != nullptr && primary) {
                    stats->sprite_profile = sprites.table.profile;
                    stats->sprite_atlases = sprites.table.atlases.size();
                    stats->sprite_layers = sprites.layers;
                    stats->sprites = sprites.table.sprites.size();
                    stats->sprite_sources_shipped = shipped;
                    stats->sprite_bytes = sprites.bytes;
                }
                // a blob the texture stage packs already (a material samples the sprite texture with the same settings) ships once
                std::set<std::string, std::less<>> shipped_files;
                for (const PackItem& item : c.items) shipped_files.insert(item.files.begin(), item.files.end());
                if (pack_files != nullptr) for (const Collected::TexturePackFile& f : *pack_files) shipped_files.insert(f.path);
                for (detail::SpriteStageBlob& blob : sprites.blobs) {
                    // each blob goes under the pack rules of its atlas or texture
                    const auto oit = item_by_key.find("asset:" + blob.owner);
                    if (oit == item_by_key.end()) { error = "sprite derivation " + blob.path + " of assets/" + blob.owner + " has no pack item to follow"; return false; }
                    std::string owner = c.items[oit->second].key;
                    const auto record_sprite = [&](const std::string& pth) {
                        c.note_derivation(pth, "sprite_atlas", "assets/" + blob.owner);
                        for (const auto& [member, atlas_owner] : sprites.members)
                            if (atlas_owner == blob.owner) c.note_derivation(pth, "sprite_atlas", "assets/" + member);
                    };
                    if (pack_files == nullptr) {
                        record_sprite(blob.path);
                        if (!shipped_files.contains(blob.path)) c.sprite_blobs.push_back({std::move(blob.path), std::move(owner), std::move(blob.bytes)});
                        continue;
                    }
                    if (blob.format_neutral) {
                        if (!shipped_files.contains(blob.path) && shared_sprite_files.insert(blob.path).second)
                            c.sprite_blobs.push_back({std::move(blob.path), std::move(owner), std::move(blob.bytes)});
                        continue;
                    }
                    // a texture pack takes the blob from the derivation cache
                    const std::string full = db.derivations().path_of(blob.key);
                    const std::string rel = relative_to(root, full);
                    if (!platform::exists(full)) { error = "sprite derivation of assets/" + blob.owner + " for " + std::string(prof) + " is not in the cache"; return false; }
                    record_sprite(rel);
                    if (!shipped_files.insert(rel).second) continue;
                    pack_files->push_back({rel, std::move(owner), Compression::Deflate});
                }
            }
            if (primary) {
                if (pack_derived_textures && materials_with_2d_textures > 0 && table.textures.empty()) {
                    warnings.push_back("textures: 0 material textures derived while " + std::to_string(materials_with_2d_textures) +
                                       " shipped material" + (materials_with_2d_textures == 1 ? "" : "s") + " name textures");
                }
                if (terrain_materials_with_textures > 0) {
                    bool any_terrain_layer = false;
                    for (const PendingTerrainTextures& pt : terrain_textures)
                        if (!pt.plan.source_paths.empty()) { any_terrain_layer = true; break; }
                    if (!any_terrain_layer) {
                        warnings.push_back("textures: 0 terrain layer textures derived while " + std::to_string(terrain_materials_with_textures) +
                                           " shipped terrain material" + (terrain_materials_with_textures == 1 ? "" : "s") + " name layer textures");
                    }
                }
                if (stats != nullptr) {
                    stats->texture_profile = table.profile;
                    stats->material_textures = table.textures.size();
                    stats->textures_stripped = static_cast<std::uint64_t>(std::count_if(table.textures.begin(), table.textures.end(), [](const auto& kv) { return !kv.second.source; }));
                }
            }
            const std::string file = platform::join(root, table_rel);
            if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_text(file, assets::texture_table_json(table))) {
                error = "cannot write the texture table " + file;
                return false;
            }
            PackItem it;
            it.key = "file:" + table_rel;
            it.type = "project";
            it.folder = table_rel;
            it.names = {it.folder};
            it.files = {it.folder};
            it.sources = {it.folder};
            c.items.push_back(std::move(it));

            // Client impostors (manual 15, 28): derive JAGEIMT2 for each distinct (frames, frame_size) across the profile's tiers, and pack only JAGEIMT2.
            {
                const Value* profile_settings = nullptr;
                for (const scene::Profile& pr : p.profiles()) if (pr.name == build_profile) profile_settings = &pr.settings;
                const std::vector<std::string> tiers = renderer::quality_tier_names(p.settings(), profile_settings);
                std::vector<renderer::RenderSettings> tier_settings;
                std::set<std::pair<std::uint32_t, std::uint32_t>> seen_grids;
                for (const std::string& tier : tiers) {
                    renderer::QualityRequest qr;
                    qr.project_settings = &p.settings();
                    qr.profile_settings = profile_settings;
                    qr.profile = build_profile;
                    qr.family = effective_family;
                    qr.tier = tier;
                    const renderer::QualityResolution qres = renderer::resolve_quality(qr);
                    const std::pair<std::uint32_t, std::uint32_t> grid{qres.settings.impostor_frames, qres.settings.impostor_frame_size};
                    if (seen_grids.insert(grid).second) tier_settings.push_back(qres.settings);
                }
                if (tier_settings.empty()) {
                    renderer::RenderSettings rs;
                    std::vector<std::string> rissues;
                    renderer::render_settings_from_json(renderer::project_renderer_json(p.settings(), profile_settings, build_profile, effective_family), rs, rissues);
                    tier_settings.push_back(rs);
                }
                const bool own_jobs = !jobs::started();
                if (own_jobs) jobs::start();
                struct JobsGuard { bool own; ~JobsGuard() { if (own) jobs::stop(); } } jobs_guard{own_jobs};

                std::map<std::string, std::size_t, std::less<>> doc_item_by_key;
                for (std::size_t idx = 0; idx < c.items.size(); ++idx) doc_item_by_key[c.items[idx].key] = idx;

                scene::ProjectChecks checks(p);
                auto derive_doc = [&](const scene::Document& expanded, const std::string& doc_label, const std::string& owner_key) -> bool {
                    if (primary) {
                        std::vector<scene::Issue> issues;
                        checks.validate(expanded, issues);
                        for (const auto& issue : issues) warnings.push_back("document " + doc_label + ": " + issue.text());
                    }
                    bool has_impostor = false;
                    for (const scene::LocalId id : expanded.all()) {
                        if (const scene::Entity* e = expanded.find(id); e != nullptr && e->components.contains("Impostor")) { has_impostor = true; break; }
                    }
                    if (!has_impostor) return true;
                    for (const renderer::RenderSettings& rs : tier_settings) {
                        std::vector<renderer::ProjectImpostor> impostors;
                        std::string ierr;
                        renderer::ImpostorDerivation how;
                        how.texture_table = &table;
                        how.model_hash_overrides = &stripped_model_hashes;
                        how.write_captures = true;
                        how.wrote_capture = &captures_written;
                        how.device = &capture_device;
                        if (!renderer::derive_project_impostors(p, db, expanded, rs, prof, impostors, ierr, how)) {
                            error = "impostor derivation failed in " + doc_label + ": " + ierr;
                            return false;
                        }
                        for (const renderer::ProjectImpostor& pi : impostors) {
                            const std::string full = db.derivations().path_of(pi.packed_derivation);
                            platform::FileInfo info;
                            if (!platform::stat(full, info)) {
                                error = "packed impostor derivation missing for " + doc_label + "/" + pi.name;
                                return false;
                            }
                            const std::string rel = relative_to(root, full);
                            // the bake follows its mesh, else its document; what else it carries is checked against that pack
                            std::size_t target_item = c.items.size();
                            if (const long midx = resolve(pi.mesh); midx >= 0) {
                                if (const auto tit = item_by_key.find("asset:" + db.records()[static_cast<std::size_t>(midx)].path); tit != item_by_key.end()) target_item = tit->second;
                            }
                            if (target_item == c.items.size()) {
                                if (const auto dit = doc_item_by_key.find(owner_key); dit != doc_item_by_key.end()) target_item = dit->second;
                            }
                            if (target_item == c.items.size()) { error = "impostor " + doc_label + "/" + pi.name + " has no pack item to follow: neither its mesh nor its document is an item of the build"; return false; }
                            if (!claim(rel, target_item, primary)) continue;
                            if (stats != nullptr && primary) {
                                stats->impostors.push_back(ImpostorReport{doc_label + "/" + pi.name, pi.blob.atlas_size, info.size, pi.packed_hit, pi.written});
                                stats->impostor_bytes += info.size;
                            }
                            if (primary)
                                for (const std::string& source : pi.sources)
                                    if (const auto sit = item_by_key.find("asset:" + source); sit == item_by_key.end() || sit->second != target_item)
                                        c.derived.carried.push_back({"impostor " + doc_label + "/" + pi.name, c.items[target_item].key, "asset:" + source});
                            for (const std::string& source : pi.sources)
                                c.note_derivation(rel, "impostor", "assets/" + source);
                            if (pi.sources.empty())
                                c.note_derivation(rel, "impostor", !pi.mesh.empty() ? ("assets/" + pi.mesh) : doc_label);
                            if (pack_files != nullptr) {
                                pack_files->push_back({rel, c.items[target_item].key});
                                continue;
                            }
                            c.items[target_item].files.push_back(rel);
                            c.items[target_item].sources.push_back(rel);
                        }
                    }
                    return true;
                };

                std::vector<scene::DocumentEntry> docs = p.documents();
                std::sort(docs.begin(), docs.end(), [](const scene::DocumentEntry& a, const scene::DocumentEntry& b) { return a.path < b.path; });
                for (const scene::DocumentEntry& d : docs) {
                    if (d.kind != "scene" && d.kind != "prefab" && d.kind != "world") continue;
                    if (!shipped(d, development)) continue;
                    scene::Document doc, expanded;
                    std::vector<scene::Issue> dissues;
                    std::string load_error;
                    if (!p.load_document(d.name, doc, dissues, load_error)) {
                        // a document the project root refuses is named; one that is only missing stays a quiet skip
                        if (std::string refused_folder; !p.document_path(d, "", refused_folder, load_error)) warnings.push_back("document " + d.name + " is not derived: " + load_error);
                        continue;
                    }
                    scene::PrefabCache prefabs;
                    (void)scene::expand_prefabs(doc, scene::project_prefab_loader(p, prefabs), expanded, dissues, prefabs);
                    for (const scene::Issue& i : dissues) {
                        const platform::PathRefusal refused = i.field == "prefab" ? prefabs.refusal(i.expected) : platform::PathRefusal::None;
                        if (refused != platform::PathRefusal::None && refused != platform::PathRefusal::WindowsName) warnings.push_back("document " + d.name + ": " + i.text());
                    }
                    if (!derive_doc(expanded, d.name, "document:" + d.name)) return false;
                }
                scene::PrefabCache chunk_prefabs;
                for (const PackItem& item : c.items) {
                    if (item.type != "chunk") continue;
                    scene::Document chunk, expanded;
                    std::vector<scene::Issue> issues;
                    std::string folder, why;
                    if (!bounds.keeps(item.folder, folder)) { error = bounds.error(); return false; }
                    if (!p.load_folder(folder, chunk, issues, why)) { error = item.key + ": " + why; return false; }
                    (void)scene::expand_prefabs(chunk, scene::project_prefab_loader(p, chunk_prefabs), expanded, issues, chunk_prefabs);
                    const std::string name = item.key.substr(6);
                    if (!derive_doc(expanded, name, "document:" + name.substr(0, name.find('/')))) return false;
                }
            }
            return true;
        };
        bool derived = true;
        if (!c.texture_format_packs) {
            derived = derive_profile(texture_profile, std::string(assets::kTextureTablePath), std::string(assets::kSpriteBuildTablePath), nullptr, true);
        } else {
            c.texture_packs.reserve(texture_packs.formats.size());
            for (const std::string& f : texture_packs.formats) {
                c.texture_packs.push_back(Collected::TexturePackFiles{f, std::string(assets::texture_format_profile(f)), assets::texture_format_table_path(texture_packs, f), assets::texture_format_pack(f), {}});
                Collected::TexturePackFiles& tp = c.texture_packs.back();
                derived = derive_profile(tp.profile, tp.table, assets::sprite_format_table_path(texture_packs, f), &tp.files, c.texture_packs.size() == 1);
                if (!derived) break;
            }
        }
        // the captures written above get their manifest entries, which the next build asks for, also when this one fails; its records stay as they were read
        if (captures_written) {
            assets::Database listed(p.resolved_root());
            std::string unlisted;
            if (!listed.open()) {
                unlisted = "the asset database of " + root + " did not open again for the captures under assets/impostors";
            } else {
                listed.set_listing(assets::Listing::Assign);
                listed.scan();
                if (!listed.save_manifest()) unlisted = "the captures under assets/impostors did not get their entries in assets.manifest.json";
            }
            if (!unlisted.empty()) { error = derived ? unlisted : error + "; " + unlisted; return false; }
        }
        if (!derived) return false;
    }
    // Keep an asset or document input with its owner, even when a shader beside project.json includes it.
    if (!c.derived.renderer_shaders.empty()) {
        auto remaining = c.derived.renderer_shaders;
        for (const PackItem& item : c.items)
            for (const std::string& path : item.files) remaining.erase(path);
        for (const std::string& path : remaining) {
            if (path.starts_with("assets/")) { error = "shader input " + path + " has no asset in the build"; return false; }
            PackItem item;
            item.key = "file:" + path;
            item.type = "project";
            item.folder = path;
            item.names = item.files = item.sources = {path};
            c.items.push_back(std::move(item));
        }
    }
    for (PackItem& it : c.items) {
        std::vector<std::pair<std::string, std::string>> both;
        for (std::size_t k = 0; k < it.files.size(); ++k) both.emplace_back(it.files[k], it.sources[k]);
        std::sort(both.begin(), both.end());
        it.files.clear();
        it.sources.clear();
        for (auto& [f, s] : both) {
            std::string full;
            platform::FileInfo info;
            if (bounds.keeps(s, full) && platform::stat(full, info)) it.bytes += info.size;
            it.files.push_back(std::move(f));
            it.sources.push_back(std::move(s));
        }
    }
    std::sort(c.items.begin(), c.items.end(), [](const PackItem& a, const PackItem& b) { return a.key < b.key; });
    std::sort(c.records.begin(), c.records.end(), [](const Value& a, const Value& b) { return a.find("path")->as_string() < b.find("path")->as_string(); });
    if (error = bounds.error(); !error.empty()) return false;
    c.heads.report.omitted = std::move(head_choice.omitted);
    for (const auto& [id, area] : head_choice.measured)
        warnings.push_back("coarse always " + assets::AssetId{id}.str() + ": silhouette " + std::to_string(area) + "%");
    clock.end("derive");
    return true;
}

using OutFile = LayoutFile;

// The exporter options of the build: each one the platform's exporter declares, an option of another exporter refused naming it.
bool check_exporter_options(const Exporter& exporter, const BuildOptions& o, std::string& error) {
    const auto declares = [](const Exporter& e, std::string_view name) { return std::any_of(e.options().begin(), e.options().end(), [&](const ExporterOption& x) { return x.name == name; }); };
    for (const auto& [name, value] : o.exporter_options) {
        if (declares(exporter, name)) continue;
        for (const Exporter* other : exporters()) {
            if (!declares(*other, name)) continue;
            std::string list;
            const std::span<const ExporterOption> opts = other->options();
            for (std::size_t i = 0; i < opts.size(); ++i) list += (i == 0 ? "" : i + 1 == opts.size() ? " and " : ", ") + std::string("--") + std::string(opts[i].name);
            error = list + " build " + std::string(detail::article(other->display_name())) + " " + std::string(other->display_name()) + " client: add --platform " + std::string(other->name());
            return false;
        }
        error = "--" + name + " is an option of no exporter";
        return false;
    }
    return true;
}

// What the previous build of this project and platform read and wrote: file stamps with their hashes and the packs by input.
class BuildState {
public:
    struct Stamp { std::uint64_t size = 0; std::int64_t modified = 0; core::Sha256 hash; bool settled = false; std::int64_t changed = 0; };

    // files below `root` are kept by their place in the project, so a renamed or moved project finds its stamps
    BuildState(std::string path, std::string out, std::string root, bool has_volume_clock, std::int64_t volume_clock)
        : path_(std::move(path)), out_(platform::normalize(out)), root_(platform::normalize(root)),
          has_volume_clock_(has_volume_clock), volume_clock_(volume_clock) {}

    [[nodiscard]] std::string key(const std::string& file) const {
        const std::string n = platform::normalize(file);
        return n.starts_with(root_ + "/") ? n.substr(root_.size() + 1) : file;
    }
    [[nodiscard]] static std::string recorded_out(const Value& state, const std::string& root) {
        const std::string out = detail::string_or_empty(state, "out");
        return out.empty() || platform::is_absolute(out) ? out : platform::join(platform::normalize(root), out);
    }

    void load(bool clean) {
        if (clean) return;
        std::string ignored;
        Value v;
        if (!read_json(path_, v, ignored) || platform::normalize(recorded_out(v, root_)) != out_) return;
        started_ = v.find("started") != nullptr ? v.find("started")->as_int() : 0;
        const auto stamps = [](const Value* list, std::map<std::string, Stamp>& to) {
            if (list == nullptr || list->type() != Type::Array) return;
            for (const Value& e : list->as_array()) {
                Stamp s;
                if (e.type() != Type::Array || e.as_array().size() < 4 || e.as_array().size() > 6 || !parse_hash(e.as_array()[3].as_string(), s.hash)) continue;
                s.size = static_cast<std::uint64_t>(e.as_array()[1].as_int());
                s.modified = e.as_array()[2].as_int();
                s.settled = e.as_array().size() >= 5 && e.as_array()[4].type() == Type::Bool && e.as_array()[4].as_bool();
                if (e.as_array().size() == 6 && e.as_array()[5].type() == Type::Int) s.changed = e.as_array()[5].as_int();
                to[e.as_array()[0].as_string()] = s;
            }
        };
        stamps(v.find("sources"), old_sources_);
        stamps(v.find("outputs"), old_outputs_);
        if (const Value* packs = v.find("packs"); packs != nullptr && packs->type() == Type::Object)
            for (const auto& [input, parts] : packs->as_object()) for (const Value& f : parts.as_array()) if (detail::inside_build(f.as_string())) old_packs_[input].push_back(f.as_string());
    }

    // Only a finished build publishes the requests for a particular set of inputs and lists.
    static bool census(const std::string& file, const std::string& key, const std::string& lists,
                       std::map<std::string, detail::CensusRequest>& requests, std::string& build) {
        Value memo;
        std::string ignored;
        if (!read_json(file, memo, ignored) || memo.type() != Type::Object || detail::string_or_empty(memo, "key") != key) return false;
        build = detail::string_or_empty(memo, "build");
        const Value* rows = memo.find("requests");
        if (build.size() != 64 || build.find_first_not_of("0123456789abcdef") != std::string::npos ||
            rows == nullptr || rows->type() != Type::Array || rows->as_array().empty()) return false;
        if (detail::string_or_empty(memo, "checksum") != core::sha256(key + build + lists + core::json::write_line(*rows)).hex()) return false;
        for (const Value& row : rows->as_array()) {
            if (row.type() != Type::Array || row.as_array().size() != 3) return false;
            const auto& fields = row.as_array();
            if (std::ranges::any_of(fields, [](const Value& v) { return v.type() != Type::String || v.as_string().empty(); })) return false;
            requests[fields[0].as_string()].add(fields[1].as_string(), fields[2].as_string());
        }
        return true;
    }

    void census_ran(const std::string& pass, const std::string& key, std::map<std::string, detail::CensusRequest> requests, std::string file, std::string lists) {
        census_[pass] = CensusMemo{key, std::move(requests), std::move(file), std::move(lists)};
    }

    // a source's hash from its settled stamp (assets::stamp_verdict), else read into `bytes` and settled against the volume clock
    bool hash(const std::string& file, core::Sha256& out, std::uint64_t& size, std::vector<std::uint8_t>* bytes) {
        platform::FileInfo info;
        if (!platform::stat_with_change_time(file, info)) return false;
        size = info.size;
        const std::string k = key(file);
        const auto it = old_sources_.find(k);
        if (it != old_sources_.end() && assets::stamp_verdict(info, it->second.size, it->second.modified, it->second.settled, it->second.changed) == assets::StampVerdict::Same) {
            out = it->second.hash;
            Stamp& kept = sources_[k] = it->second;
            if (kept.changed == 0) kept.changed = info.changed_ns;
            return true;
        }
        std::vector<std::uint8_t> local;
        std::vector<std::uint8_t>& b = bytes != nullptr ? *bytes : local;
        if (!platform::read_file(file, b)) return false;
        out = core::sha256(b);
        size = b.size();
        const bool settled = has_volume_clock_ && info.size == size && assets::stamp_settles(info.modified_ns, volume_clock_);
        sources_[k] = Stamp{size, info.modified_ns, out, settled, info.changed_ns};
        return true;
    }

    // An output file of the previous build that is still in the folder as that build wrote it.
    bool output_unchanged(const std::string& rel, Stamp& stamp) const {
        const auto it = old_outputs_.find(rel);
        platform::FileInfo info;
        if (it == old_outputs_.end() || !platform::stat(platform::join(out_, rel), info) || info.size != it->second.size || info.modified_ns != it->second.modified) return false;
        stamp = it->second;
        return true;
    }

    // The part files the previous build wrote for a pack input, when every one is unchanged.
    bool pack_parts(const std::string& input, std::vector<std::string>& files) const {
        const auto it = old_packs_.find(input);
        if (it == old_packs_.end()) return false;
        Stamp ignored;
        for (const std::string& f : it->second) if (!output_unchanged(f, ignored)) return false;
        files = it->second;
        return true;
    }

    // The files the folder's manifest lists, as the folder holds them now (after a code base rewrote the game library).
    void wrote(const Value& manifest) {
        const Value* files = manifest.find("files");
        if (files == nullptr || files->type() != Type::Array) return;
        for (const Value& f : files->as_array()) {
            platform::FileInfo info;
            core::Sha256 h;
            const std::string rel = detail::string_or_empty(f, "path");
            if (detail::inside_build(rel) && parse_hash(detail::string_or_empty(f, "hash"), h) && platform::stat(platform::join(out_, rel), info)) outputs_[rel] = Stamp{info.size, info.modified_ns, h};
        }
    }
    void pack(const std::string& input, const std::string& file) { packs_[input].push_back(file); }

    bool save(std::int64_t started, const std::string& build, std::vector<std::string>& warnings) const {
        const auto list = [](const std::map<std::string, Stamp>& from, bool with_settled) {
            Array a;
            for (const auto& [p, s] : from) {
                Array row{Value(p), Value(s.size), Value(s.modified), Value(s.hash.hex())};
                if (with_settled) row.emplace_back(s.settled);
                if (with_settled && s.changed != 0) row.emplace_back(s.changed);
                a.emplace_back(std::move(row));
            }
            return Value(std::move(a));
        };
        Object packs;
        for (const auto& [input, files] : packs_) packs.emplace_back(input, Value(Array(files.begin(), files.end())));
        Object o;
        o.emplace_back("format", Value("jage-build-state"));
        o.emplace_back("out", Value(key(out_)));
        o.emplace_back("started", Value(started));
        o.emplace_back("sources", list(sources_, true));
        o.emplace_back("outputs", list(outputs_, false));
        o.emplace_back("packs", Value(std::move(packs)));
        for (const auto& [pass, m] : census_) {
            if (m.key.empty()) continue;
            Array requests;
            for (const auto& [hex, r] : m.requests) {
                requests.emplace_back(Array{Value(hex), Value(r.status), Value(r.line)});
                for (const auto& line : r.aliases) requests.emplace_back(Array{Value(hex), Value(r.status), Value(line)});
            }
            Value memo(Object{{"key", Value(m.key)}, {"requests", Value(std::move(requests))}});
            if (!m.file.empty()) {
                memo.set("build", Value(build));
                memo.set("checksum", Value(core::sha256(m.key + build + m.lists + core::json::write_line(*memo.find("requests"))).hex()));
                if (!platform::write_text(m.file, core::json::write_line(memo))) warnings.push_back("cannot save the shader census in " + m.file);
                memo.erase("build");
                memo.erase("checksum");
            }
            o.emplace_back(pass.empty() ? std::string("census") : "census-" + pass, std::move(memo));
        }
        return platform::create_directories(std::string(platform::parent_path(path_))) && platform::write_text(path_, core::json::write(Value(std::move(o))) + "\n");
    }

private:
    static bool parse_hash(std::string_view hex, core::Sha256& out) {
        if (hex.size() != 64) return false;
        for (std::size_t i = 0; i < 32; ++i) {
            const auto r = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, out.bytes[i], 16);
            if (r.ec != std::errc() || r.ptr != hex.data() + i * 2 + 2) return false;
        }
        return true;
    }
    std::string path_, out_, root_;
    std::int64_t started_ = 0;
    bool has_volume_clock_ = false;
    std::int64_t volume_clock_ = 0;
    std::map<std::string, Stamp> old_sources_, old_outputs_, sources_, outputs_;
    std::map<std::string, std::vector<std::string>> old_packs_, packs_;
    struct CensusMemo {
        std::string key;
        std::map<std::string, detail::CensusRequest> requests;
        std::string file, lists;
    };
    std::map<std::string, CensusMemo> census_;
};

// The key of a pack's bytes: everything write_pack and the split read, with the packages by content.
std::string pack_input(std::string_view name, std::uint64_t chunk, std::uint64_t align, std::uint64_t align_from, std::uint64_t max_size, const PackKey* key, const std::vector<std::pair<core::Sha256, Compression>>& packages) {
    core::Sha256Stream s;
    s.update("jage-pack-input 6\n");
    s.update(std::string(name) + "\n" + std::to_string(chunk) + "\n" + std::to_string(align_from) + "\n" + std::to_string(max_size) + "\n" + (align == 0 ? std::string() : "align " + std::to_string(align) + "\n"));
    if (key != nullptr) s.update(core::sha256(std::span<const std::uint8_t>(key->data(), key->size())).hex() + "\n");
    for (const auto& [hash, compression] : packages) s.update(hash.hex() + " " + std::to_string(static_cast<int>(compression)) + "\n");
    return s.finish().hex();
}

bool add_code(const std::string& file, const std::string& dir, std::vector<OutFile>& out, std::vector<std::string>& listed, std::string& error) {
    if (!platform::exists(file)) { error = "no game code at " + file; return false; }
    const std::string name(platform::file_name(file));
    const std::string dest = dir + "/" + name;
    if (std::ranges::any_of(listed, [&](const std::string& l) { return same_file_name(l, dest); })) { error = "two game code files are named " + name; return false; }
    listed.push_back(dest);
    out.push_back(OutFile{dest, "code", file, {}, false});
    // an assembly's dependency and runtime files travel beside it
    const std::string_view ext = platform::extension(file);
    const std::string stem = file.substr(0, file.size() - ext.size());
    for (const char* sibling : {".deps.json", ".runtimeconfig.json"})
        if (ext == ".dll" && platform::exists(stem + sibling)) out.push_back(OutFile{dir + "/" + std::string(platform::file_name(stem)) + sibling, "code", stem + sibling, {}, false});
    return true;
}

// player.native_libraries of the runtime's identifier, each checked and listed as code beside the player; a server build reads none
// An APK's packages bring every ABI of player.android_abis with one set of file names per ABI, as the project's own libraries must.
bool check_package_abis(std::span<const assets::GamePackage> closure, std::span<const std::string> abis, std::string& error) {
    for (const assets::GamePackage& p : closure)
        for (const auto& [member, parts] : {std::pair<std::string_view, const decltype(p.modules)*>{"native_libraries", &p.native_libraries}, std::pair<std::string_view, const decltype(p.modules)*>{"modules", &p.modules}}) {
            std::map<std::string, std::set<std::string>> names;
            for (const auto& [key, list] : *parts) {
                if (key != "arm64-v8a" && key != "armeabi-v7a") continue;
                for (const std::string& f : list) names[key].insert(std::string(platform::file_name(f)));
            }
            if (names.empty()) continue;
            for (const std::string& abi : abis) {
                if (!names.contains(abi)) { error = "package " + p.name + " " + p.version + " has no " + std::string(member) + " for the Android ABI " + abi + ", which player.android_abis lists"; return false; }
                if (names[abi] != names.begin()->second) { error = "package " + p.name + " " + p.version + " names other " + std::string(member) + " files for " + abi + " than for " + names.begin()->first + ": every ABI brings the same file names"; return false; }
            }
        }
    return true;
}

bool is_dll_name(std::string_view name) { return name.size() > 4 && same_file_name(name.substr(name.size() - 4), ".dll"); }

// a shipped image that needs Microsoft's Visual C++ redistributable, which a static-runtime player does not bring (manual 28, "Windows: what a build ships")
void warn_vc_runtime(std::string_view shipped, std::span<const std::uint8_t> bytes, std::vector<std::string>& warnings) {
    const std::vector<std::string> dlls = vc_runtime_imports(bytes);
    if (dlls.empty()) return;
    std::string names;
    for (const std::string& d : dlls) names += (names.empty() ? "" : ", ") + d;
    warnings.push_back(std::string(shipped) + " imports " + names + ": a machine without Microsoft's Visual C++ redistributable cannot load it; link it with the static runtime "
                       "(/MT, MSVC_RUNTIME_LIBRARY MultiThreaded) or ship the redistributable with the game");
}

// player.native_libraries of the runtime's identifier and the closure's libraries of `package_key`, each checked and listed as code
bool place_native_libraries(const Value& settings, std::string_view root, const BuildOptions& o, ExportJob& job, std::span<const PackageNativeFile> packages, std::string_view package_key,
                            std::vector<OutFile>& files, std::vector<std::string>& code_paths, Array& listed, BuildResult& result, std::string& error) {
    const std::optional<std::string> own = job.native_library_key();
    if (!own) return true;
    const std::string key = o.server ? std::string() : *own;
    std::vector<std::string> libs;
    bool named = false;
    if (!native_libraries(settings, root, key, libs, named, error)) return false;
    const bool package_libs = std::ranges::any_of(packages, [](const PackageNativeFile& f) { return !f.module; });
    if (!named && !package_libs) return true;
    if (o.server && named) result.notes.emplace_back("a server build ships none of player.native_libraries; it ships server_native_libraries of packages");
    if (!o.server && named && key.empty()) {
        result.notes.emplace_back(std::string("the runtime names no runtime identifier (an engine without NativeAOT): player.native_libraries is not read") + (package_libs ? ", nor the native libraries of packages" : ""));
        return true;
    }
    if (!o.server && named && libs.empty()) result.notes.emplace_back("player.native_libraries names no library for " + key + ", the runtime's identifier");
    const std::string folder = job.native_library_folder();
    const std::string lib_key = key.empty() ? std::string(package_key) : key;
    const auto place = [&](const std::string& f, const std::string& owner) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(f, bytes)) return cannot_read(f, error);
        const std::string name(platform::file_name(f));
        if (!check_desktop_library(bytes, name, lib_key, error)) { if (owner != "player.native_libraries") error = owner + ": " + error; return false; }
        const std::string path = folder.empty() ? name : folder + "/" + name;
        warn_vc_runtime("the native library " + path + " of " + owner, bytes, result.warnings);
        for (const OutFile& x : files)
            if (same_file_name(x.path, path)) {
                error = owner + " " + lib_key + ": " + name + " is the name of a file the build writes itself (" + x.path + ")";
                if (std::ranges::any_of(result.native_libraries, [&](const NativeLibraryReport& r) { return r.file == x.path; })) error = owner + " brings the native library " + name + ", which " + x.source + " brings as well";
                return false;
            }
        OutFile lib{path, "code", f, {}, false};
        if (!job.add_native_library(lib, error)) return false;
        files.push_back(std::move(lib));
        code_paths.push_back(path);
        listed.emplace_back(path);
        result.native_libraries.push_back(NativeLibraryReport{path, lib_key, bytes.size(), job.native_library_place()});
        return true;
    };
    for (const std::string& f : libs) if (!place(f, "player.native_libraries")) return false;
    for (const PackageNativeFile& f : packages) if (!f.module && !place(f.file, "package " + f.package)) return false;
    return true;
}

// A streamed world of the build (manual 41): its index, and per record a server build's chunk package.
struct WorldShip {
    std::string name, index_source;  // index_source: the index file below the project's cache
    bool server = false;
    std::vector<std::uint8_t> index;
    std::vector<std::int64_t> item;      // per record: the chunk's item, -1 without a package
    std::vector<core::Sha256> hash;      // per record: the package's SHA-256
    std::vector<std::uint64_t> size;
    std::vector<core::Sha256> proxy_hash;   // per record, a client build: the far-field proxy package's, size 0 without one
    std::vector<std::uint64_t> proxy_size;
    std::vector<streaming::NavigationEntry> navigation;  // a server build: index section 9 from the packages' section 7
    std::string far_source;              // a world with terrain: its terrain.jagefar below the build cache
    std::uint64_t far_size = 0;
    std::string terrain_layers_source;   // terrain.layers.json beside terrain.jagefar
    std::uint64_t terrain_layers_size = 0;
    std::vector<std::string> terrain_layer_blobs;  // project-relative cache/derived/<key> paths shipped with the world
    std::vector<std::string> terrain_layer_sources;  // assets/-relative source PNGs derived into terrain_layer_blobs
    std::vector<std::string> unsourced_proxies;      // a client build: chunks whose far-field bake names no sources
};

bool bind_chunk_meshes(const scene::Project& project, const scene::Document& chunk, std::vector<std::string>& issues) {
    std::set<std::uint64_t> bound;
    return physics::bind_document_meshes(project, chunk, bound, issues);
}
// the bake of `jage streaming package` binds as the pack builder does
const bool g_chunk_binder = (streaming::set_bake_mesh_binder(&bind_chunk_meshes), streaming::set_bake_mesh_digester(&physics::mesh_asset_digests), true);

struct BakeTask {
    bool client = false;
    const scene::Project* project = nullptr;
    const streaming::WorldIndex* index = nullptr;
    assets::DerivationCache* cache = nullptr;
    const std::vector<std::uint32_t>* queued = nullptr;
    const std::vector<std::string>* dirs = nullptr;    // per queued entry
    std::vector<core::Sha256>* keys = nullptr;         // per record
    std::vector<std::string>* errors = nullptr;        // per queued entry
    std::vector<std::vector<streaming::LeftOut>>* left_out = nullptr;  // per queued entry
    const scene::WorldGrid* grid = nullptr;
    const streaming::BuildResult* built = nullptr;
    const streaming::BakeWorld* bake_world = nullptr;
};

void bake_one(BakeTask& t, std::size_t i) {
    const std::uint32_t k = (*t.queued)[i];
    std::vector<std::uint8_t> bytes;
    streaming::PackageStats stats;
    streaming::ClientStats client_stats;
    std::vector<scene::Issue> issues;
    const streaming::ChunkSlot slot = streaming::unit_slot(*t.index, k, *t.grid, *t.built);
    const bool baked = t.client ? streaming::bake_client_chunk(*t.project, (*t.dirs)[i], slot, bytes, client_stats, issues) : streaming::bake_server_chunk(*t.project, (*t.dirs)[i], slot, bytes, stats, issues, t.bake_world);
    if (!baked) {
        (*t.errors)[i] = "chunk " + t.index->unit_name(k) + " does not bake: " + (issues.empty() ? std::string("no reason given") : issues.front().text());
        return;
    }
    // a game ships whole or not at all
    if (std::vector<streaming::LeftOut>& left_out = t.client ? client_stats.left_out : stats.left_out; !left_out.empty()) {
        for (streaming::LeftOut& l : left_out) l.chunk = t.index->unit_name(k);
        (*t.left_out)[i] = std::move(left_out);
        return;
    }
    if (stats.incomplete) {
        // under a key of its own, which the next build does not look for: it bakes the chunk again
        core::Sha256Stream h;
        h.update("incomplete");
        h.update(std::span<const std::uint8_t>((*t.keys)[k].bytes.data(), 32));
        (*t.keys)[k] = h.finish();
    }
    if (!t.cache->write((*t.keys)[k], bytes)) (*t.errors)[i] = "chunk " + t.index->unit_name(k) + ": cannot store the package in the derivation cache";
}

constexpr std::string_view kDeadNamesCure = "\nA name whose object was not found: when the object is deleted, open the world in the editor and run Tools > Empty Names of Deleted Objects (scene.empty_dead_names), then save";
bool holds_dead_names(const streaming::BuildResult& r) { return std::ranges::any_of(r.issues, [](const streaming::BuildIssue& i) { return i.names_nothing; }); }

// Every world of the project indexed (an error refuses the build); its chunks' packages of the build's target baked into the derivation cache.
// `carried`: what the far-field proxies and streamed terrain layers carry besides their owner, for the layout's check.
bool bake_worlds(const std::string& root, const scene::Project& project, const BuildOptions& o, BuildState& state, std::vector<PackItem>& items, std::vector<WorldShip>& worlds, std::vector<CarriedSource>& carried,
                 BuildResult* stats, std::string& error) {
    (void)g_chunk_binder;
    (void)stats;
    streaming::set_bake_mesh_binder(&bind_chunk_meshes);
    std::string unbaked;  // every object of every world that does not bake, a line each
    bool dead_names = false;
    const std::string tag = "cache/build/streaming-" + o.platform + (o.server ? "-server" : "");
    for (const scene::DocumentEntry& d : project.documents()) {
        if (d.kind != "world") continue;
        WorldShip w;
        w.name = d.name;
        w.server = o.server;
        const std::string dir = platform::join(platform::join(root, tag), d.name);
        if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
        streaming::BuildOptions so;
        so.state = platform::join(dir, "world.state");
        streaming::BuildResult r;
        if (!streaming::build_world_index(project, d.name, so, r, error)) { error = "world " + d.name + ": " + error; return false; }
        if (r.refusals() != 0) {
            error = "world " + d.name + " does not validate, " + std::to_string(r.errors()) + " errors (jage streaming validate):";
            for (const streaming::BuildIssue& i : r.issues) if (i.error) error += "\n  " + i.text();
            if (holds_dead_names(r)) error += kDeadNamesCure;
            return false;
        }
        streaming::digest_collider_meshes(project, r);
        w.index = std::move(r.bytes);
        w.index_source = platform::join(dir, "world.jageworld");
        {
            std::string project_index, perr;
            if (!streaming::default_index_path(project, d.name, project_index, perr)) {
                error = "world " + d.name + " index: " + perr;
                return false;
            }
            const std::string parent(platform::parent_path(project_index));
            if ((!parent.empty() && !platform::create_directories(parent)) || !platform::write_file(project_index, w.index)) {
                error = "cannot write " + project_index;
                return false;
            }
        }
        {
            streaming::WorldIndex index;
            if (!streaming::WorldIndex::parse(w.index, index, error)) return false;
            const scene::WorldGrid grid = streaming::index_grid(index);
            const core::Sha256 context = o.server ? streaming::bake_context(grid, streaming::server_schema_fingerprint()) : streaming::client_bake_context(grid, streaming::client_schema_fingerprint());
            assets::DerivationCache cache(platform::join(root, "cache/derived"), assets::CacheServerClient{}, assets::derivation_cache_max_bytes_for_project(root));
            const std::uint32_t n = index.unit_count();
            const streaming::BakeWorld bake_world(project, d.name, index, r);
            const streaming::BakeWorld* server_world = o.server ? &bake_world : nullptr;
            w.item.assign(n, -1);
            w.hash.assign(n, core::Sha256{});
            w.size.assign(n, 0);
            std::map<std::string, std::size_t, std::less<>> item_of;
            for (std::size_t i = 0; i < items.size(); ++i) if (items[i].type == "chunk") item_of[items[i].key] = i;
            std::vector<core::Sha256> keys(n);
            std::vector<std::uint32_t> queued;
            std::vector<std::string> dirs;
            for (std::uint32_t k = 0; k < n; ++k) {
                if (!index.unit_present(k) || r.unit_dirs[k].empty()) continue;
                const std::string chunk = index.unit_name(k);
                const auto it = item_of.find("chunk:" + d.name + "/" + r.unit_dirs[k]);
                if (it == item_of.end()) { error = "world " + d.name + ": chunk " + chunk + " has no item"; return false; }
                w.item[k] = static_cast<std::int64_t>(it->second);
                keys[k] = streaming::unit_package_key(context, index, k, r, o.server ? streaming::PackageTarget::Server : streaming::PackageTarget::Client, server_world);
                if (!cache.touch(keys[k])) { queued.push_back(k); dirs.push_back(platform::join(root, items[it->second].folder)); }
            }
            std::vector<std::string> errors(queued.size());
            std::vector<std::vector<streaming::LeftOut>> left_out(queued.size());
            {
                BakeTask task;
                task.client = !o.server;
                task.project = &project;
                task.index = &index;
                task.cache = &cache;
                task.queued = &queued;
                task.dirs = &dirs;
                task.keys = &keys;
                task.errors = &errors;
                task.left_out = &left_out;
                task.grid = &grid;
                task.built = &r;
                task.bake_world = server_world;
                streaming::for_each_chunk(queued.size(), 0, "jage-chunk-bake", [&task](std::size_t i) { bake_one(task, i); });
            }
            for (std::size_t i = 0; i < queued.size(); ++i)
                if (!errors[i].empty()) unbaked += "\n  world " + d.name + ": " + errors[i];
            std::vector<streaming::LeftOut> objects;
            for (std::vector<streaming::LeftOut>& l : left_out) objects.insert(objects.end(), std::make_move_iterator(l.begin()), std::make_move_iterator(l.end()));
            streaming::add_object_issues(d.name, r, objects);
            for (const streaming::BuildIssue& i : r.issues) if (i.issue.unknown_field) core::emit(core::Severity::Warning, "build", "world " + d.name + ": " + i.issue.text());
            for (const streaming::LeftOut& l : objects) unbaked += "\n  world " + d.name + ": " + l.text();
            dead_names = dead_names || holds_dead_names(r);
            if (!unbaked.empty()) continue;  // the other worlds' objects join the list
            for (std::uint32_t k = 0; k < n; ++k) {
                if (w.item[k] < 0) continue;
                PackItem& ci = items[static_cast<std::size_t>(w.item[k])];
                const std::string source = cache.path_of(keys[k]);
                if (!state.hash(source, w.hash[k], w.size[k], nullptr)) return cannot_read(source, error, "the package of chunk " + index.unit_name(k) + " at " + source);
                ci.files = {"streaming/" + d.name + (o.server ? "/server/" : "/client/") + index.unit_name(k) + ".jagechunk"};
                ci.sources = {relative_to(root, source)};
                ci.bytes = w.size[k];
                if (o.server && streaming::section_baker().bake != nullptr) {
                    std::vector<std::uint8_t> package;
                    if (!platform::read_file(source, package)) return cannot_read(source, error, "the package of chunk " + index.unit_name(k) + " at " + source);
                    if (!streaming::add_navigation_summary(package, w.navigation, error)) { error = "world " + d.name + ": chunk " + index.unit_name(k) + ": " + error; return false; }
                }
            }
            // the world's far terrain ships beside its index: a client draws it, a server and a client read the land under the clouds from it
            const std::string far = platform::join(dir, streaming::kFarTerrainFile);
            streaming::FarTerrainResult fr;
            std::string chunks_dir;
            if (!project.scene_path(d.name, "chunks", chunks_dir, error) || !streaming::write_far_terrain(chunks_dir, grid, r.terrain, far, 0, fr, error, project.resolved_root().get())) { error = "world " + d.name + ": the far terrain: " + error; return false; }
            if (fr.terrain) {
                w.far_source = far;
                w.far_size = fr.bytes;
            }
            // a client build ships each chunk's far-field proxies beside its package, from the world's `jage hlod bake`; the server none
            w.proxy_hash.assign(n, core::Sha256{});
            w.proxy_size.assign(n, 0);
            if (!o.server) {
                const std::string proxies = platform::join(dir, "proxy");
                for (std::uint32_t k = 0; k < n; ++k) {
                    if (w.item[k] < 0) continue;
                    const std::string chunk = index.unit_name(k);
                    const streaming::ChunkRecord& rec = index.record(index.unit_chunk(k));
                    std::vector<std::uint8_t> bytes;
                    streaming::ProxyFolderState st = streaming::ProxyFolderState::Absent;
                    if (!streaming::pack_proxy_package(streaming::proxy_folder(project, d.name, r.unit_dirs[k]), rec.x, rec.z, r.digests[k], bytes, st, error, project.resolved_root().get())) { error = "world " + d.name + ": chunk " + chunk + ": " + error; return false; }
                    if (st == streaming::ProxyFolderState::Stale) { error = "world " + d.name + ": chunk " + chunk + " changed since its far-field bake: run jage hlod bake " + std::string(project.folder()) + " " + d.name; return false; }
                    if (st != streaming::ProxyFolderState::Packed) continue;
                    // the proxies hold rendered pixels of their meshes, materials and textures: the bake names them beside its digest
                    {
                        std::string itext, ipath, iwhy;
                        Value iv;
                        core::json::ParseError ipe;
                        const Value* sources = nullptr;
                        if (platform::checked_child(project.resolved_root().get(), streaming::proxy_folder(project, d.name, r.unit_dirs[k]), "index.json", ipath, iwhy) && platform::read_text(ipath, itext) &&
                            core::json::parse(itext, iv, ipe) && iv.type() == Type::Object)
                            sources = iv.find("sources");
                        if (sources == nullptr || sources->type() != Type::Array) w.unsourced_proxies.push_back(chunk);
                        else for (const Value& src : sources->as_array()) {
                            if (src.type() != Type::String) { error = ipath + ": a source is no path"; return false; }
                            carried.push_back({"the far-field proxies of chunk " + d.name + "/" + chunk, items[static_cast<std::size_t>(w.item[k])].key, "asset:" + src.as_string()});
                        }
                    }
                    if (!platform::create_directories(proxies)) { error = "cannot create " + proxies; return false; }
                    const std::string path = platform::join(proxies, chunk + ".jagechunk");
                    std::vector<std::uint8_t> old;
                    if ((!platform::read_file(path, old) || old != bytes) && !platform::write_file(path, bytes)) { error = "cannot write " + path; return false; }
                    if (!state.hash(path, w.proxy_hash[k], w.proxy_size[k], nullptr)) return cannot_read(path, error);
                    PackItem& ci = items[static_cast<std::size_t>(w.item[k])];
                    ci.files.push_back("streaming/" + d.name + "/proxy/" + chunk + ".jagechunk");
                    ci.sources.push_back(relative_to(root, path));
                    ci.bytes += w.proxy_size[k];
                }
                if (fr.terrain) {
#if defined(JAGE_BUILD_TERRAIN)
                    std::vector<std::uint8_t> far_bytes;
                    streaming::FarTerrain probe;
                    if (!platform::read_file(far, far_bytes) || !streaming::read_far_terrain(far_bytes, probe, error)) {
                        error = "world " + d.name + ": cannot read baked far terrain: " + error;
                        return false;
                    }
                    renderer::RenderSettings rs;
                    std::vector<std::string> rs_issues;
                    const Value* profile_settings = nullptr;
                    for (const scene::Profile& pr : project.profiles()) if (pr.name == o.profile) profile_settings = &pr.settings;
                    renderer::render_settings_from_json(renderer::project_renderer_json(project.settings(), profile_settings, o.profile), rs, rs_issues);
                    terrain::TerrainMaterial tmat;
                    tmat.layer_size = rs.terrain_layer_size;
                    tmat.normal_maps = rs.terrain_normal_maps;
                    terrain::take_masks(tmat, rs, false);
                    const auto client_setting = [&](const char* key) -> const Value* {
                        auto lookup = [&](const Value& obj) -> const Value* {
                            const Value* st = obj.find("streaming");
                            if (st == nullptr || st->type() != Type::Object) return nullptr;
                            const Value* cl = st->find("client");
                            return cl != nullptr && cl->type() == Type::Object ? cl->find(key) : nullptr;
                        };
                        if (profile_settings != nullptr) if (const Value* v = lookup(*profile_settings)) return v;
                        return lookup(project.settings());
                    };
                    const Value* tlayers = client_setting("terrain_layers");
                    const auto& project_root = *project.resolved_root();
                    std::string layers_json_path;
                    if (tlayers != nullptr && tlayers->type() == Type::String && !tlayers->as_string().empty() &&
                        !project_root.inside(tlayers->as_string(), layers_json_path, error)) {
                        error = "world " + d.name + ": terrain layers: " + error;
                        return false;
                    }
                    std::string table_surface_mat;
                    if (!layers_json_path.empty()) {
                        terrain::TerrainLayerTableOptions table;
                        if (!terrain::read_layer_table_surface_material(layers_json_path, table_surface_mat, error) || !terrain::read_layer_table_options(layers_json_path, table, error)) {
                            error = "world " + d.name + ": " + error;
                            return false;
                        }
                        terrain::take_masks(tmat, rs, table.has_depths);
                    }
                    std::string effective_surface_mat = table_surface_mat;
                    if (const Value* tsm = client_setting("terrain_surface_material"); tsm != nullptr && tsm->type() == Type::String && !tsm->as_string().empty())
                        effective_surface_mat = tsm->as_string();
                    if (!effective_surface_mat.empty()) {
                        std::string mpath, mtext, reason;
                        Value mv;
                        core::json::ParseError mpe;
                        if (!assets::project_file(project_root, effective_surface_mat, mpath, reason) || !platform::read_text(mpath, mtext) || !core::json::parse(mtext, mv, mpe) || !renderer::is_graph_material(mv)) {
                            error = "world " + d.name + ": terrain surface material " + effective_surface_mat + " must be a ShaderGraph material under assets/";
                            return false;
                        }
                        const Value* gref = mv.find("graph");
                        const std::string graph_rel = gref != nullptr && gref->type() == Type::String ? gref->as_string() : std::string();
                        std::string gpath;
                        shadergraph::Graph sgraph;
                        std::string gerr;
                        if (!assets::project_file(project_root, graph_rel, gpath, gerr) || !shadergraph::load_graph(gpath, sgraph, gerr)) {
                            error = "world " + d.name + ": terrain surface graph " + (graph_rel.empty() ? std::string("(none)") : graph_rel) + " under assets/ did not load" + (gerr.empty() ? std::string() : ": " + gerr);
                            return false;
                        }
                        const std::string graph_dir(platform::parent_path(graph_rel));
                        for (const shadergraph::Node& gn : sgraph.nodes) {
                            if (gn.kind != "CustomFunction" || gn.setting("source_type") != "file") continue;
                            const std::string inc = gn.setting("file");
                            if (inc.empty()) continue;
                            std::string ipath;
                            if (platform::is_absolute(inc, platform::PathForm::Windows) ||
                                !assets::project_file(project_root, platform::join(graph_dir, inc), ipath, reason) || !platform::exists(ipath)) {
                                error = "world " + d.name + ": terrain surface CustomFunction include " + inc + " is missing under assets/";
                                return false;
                            }
                        }
                    }
                    tmat.surface_material = table_surface_mat;
                    if (!layers_json_path.empty() || probe.head.layers > 0) {
                        core::Sha256 layers_hash, sources_hash;
                        if (!terrain::terrain_layers_descriptor_hash(layers_json_path, probe.head.layers, layers_hash, error) ||
                            !terrain::terrain_layers_sources_hash(layers_json_path, probe.head.layers, sources_hash, error)) {
                            error = "world " + d.name + ": " + error;
                            return false;
                        }
                        if (!layers_json_path.empty()) {
                            if (!terrain::load_layer_table(layers_json_path, tmat, error, true)) {
                                error = "world " + d.name + ": " + error;
                                return false;
                            }
                        } else {
                            tmat.layers = terrain::starting_layers(probe.head.layers);
                        }
                        terrain::DerivedTerrainLayersResult dres;
                        if (!terrain::derive_streamed_terrain_layers(cache, far_bytes, tmat, 512, o.profile, layers_hash, sources_hash, dres, error)) {
                            error = "world " + d.name + ": terrain layer derivation failed: " + error;
                            return false;
                        }
                        const std::string tdesc = platform::join(dir, terrain::kTerrainLayersFile);
                        std::string old_json;
                        if ((!platform::read_text(tdesc, old_json) || old_json != dres.json) && !platform::write_text(tdesc, dres.json)) {
                            error = "cannot write " + tdesc;
                            return false;
                        }
                        w.terrain_layers_source = tdesc;
                        w.terrain_layers_size = dres.json.size();
                        for (const core::Sha256& bk : dres.keys) w.terrain_layer_blobs.push_back(relative_to(root, cache.path_of(bk)));
                        for (const terrain::TerrainLayer& tl : tmat.layers) {
                            for (const std::string* sf : {&tl.albedo_file, &tl.normal_file, &tl.mask_file}) {
                                if (sf->empty()) continue;
                                std::string rel, why;
                                if (project.resolved_root()->relative_of(*sf, rel, why) && rel.starts_with("assets/")) w.terrain_layer_sources.push_back(rel.substr(7));
                            }
                        }
                        if (!tmat.colour_map_file.empty()) {
                            std::string rel, why;
                            if (project.resolved_root()->relative_of(tmat.colour_map_file, rel, why) && rel.starts_with("assets/")) w.terrain_layer_sources.push_back(rel.substr(7));
                        }
                        // the layer arrays hold every layer texture's pixels and ship with the world document
                        for (const std::string& src : w.terrain_layer_sources) carried.push_back({"the streamed terrain layers of world " + d.name, "document:" + d.name, "asset:" + src});
                        if (stats != nullptr) {
                            stats->terrain_textures_derived += dres.derived;
                            stats->terrain_textures_cached += dres.cached;
                        }
                    }
#endif
                }
            }
        }
        worlds.push_back(std::move(w));
    }
    if (!unbaked.empty()) { error = "the chunks do not bake whole:" + unbaked + std::string(dead_names ? kDeadNamesCure : ""); return false; }
    return true;
}

// Files other subsystems derive from a scene (navigation's tiles) ship in its document's item, read before the scene's entities are made.
bool derive_scene_files(const std::string& root, const scene::Project& project, const BuildOptions& o, std::vector<PackItem>& items, std::string& error) {
    if (scene::scene_files().empty()) return true;
    const std::string tag = "cache/build/scene-files-" + o.platform + (o.server ? "-server" : "");
    scene::PrefabCache prefabs;
    for (PackItem& item : items) {
        if (item.type != "scene" || !item.key.starts_with("document:")) continue;
        const std::string name = item.key.substr(9);
        scene::Document doc, expanded;
        std::vector<scene::Issue> issues;
        if (!project.load_document(name, doc, issues, error)) { error = "scene " + name + ": " + error; return false; }
        (void)scene::expand_prefabs(doc, scene::project_prefab_loader(project, prefabs), expanded, issues, prefabs);
        for (const scene::SceneFile& f : scene::scene_files()) {
            std::vector<std::uint8_t> bytes, old;
            if (std::string why; !f.bake(project, expanded, bytes, why, nullptr)) core::emit(core::Severity::Error, "build", "scene " + name + " ships without its " + std::string(f.folder) + " file: " + why);
            if (bytes.empty()) continue;
            const std::string shipped = scene::scene_file_path(f.folder, name, f.extension), source = tag + "/" + shipped, path = platform::join(root, source);
            if (!platform::create_directories(std::string(platform::parent_path(path))) || ((!platform::read_file(path, old) || old != bytes) && !platform::write_file(path, bytes))) {
                error = "cannot write " + path;
                return false;
            }
            item.files.push_back(shipped);
            item.sources.push_back(source);
        }
    }
    return true;
}

// Each world's index with its chunk packages' hashes and stored bytes, shipped in its world document's item.
bool finish_worlds(const std::string& root, const PacksDocument& packs, const Assignment& a, std::vector<PackItem>& items, std::vector<WorldShip>& worlds,
                   std::map<std::string, std::vector<std::uint8_t>>& deflated, Array& listed, std::string& error) {
    for (WorldShip& w : worlds) {
        std::vector<std::uint8_t> bytes = w.index;
        {
            streaming::TargetPackages t;
            t.target = w.server ? streaming::PackageTarget::Server : streaming::PackageTarget::Client;
            t.chunks.assign(w.item.size(), streaming::PackageEntry{});
            for (std::size_t k = 0; k < w.item.size(); ++k) {
                if (w.item[k] < 0) continue;
                const std::size_t i = static_cast<std::size_t>(w.item[k]);
                const PackDecl& d = packs.packs[static_cast<std::size_t>(a.pack_of[i])];
                if (!d.ship) { error = "pack " + d.name + " holds the chunks of world " + w.name + " and does not ship: a build ships every chunk's package"; return false; }
                std::uint64_t stored = w.size[k];
                if (const auto c = d.compression.find("chunk"); c != d.compression.end() && c->second == Compression::Deflate) {
                    std::vector<std::uint8_t> plain;
                    if (const std::string from = platform::join(root, items[i].sources.front()); !platform::read_file(from, plain)) return cannot_read(from, error, items[i].sources.front());
                    std::vector<std::uint8_t>& z = deflated[w.hash[k].hex()];
                    z = assets::zlib_deflate(plain);
                    stored = z.size();
                }
                if (d.encrypted) stored += 16;
                std::memcpy(t.chunks[k].sha256, w.hash[k].bytes.data(), 32);
                t.chunks[k].stored = stored;
            }
            if (w.server) t.navigation = w.navigation;
            std::vector<streaming::TargetPackages> targets{std::move(t)};
            if (std::any_of(w.proxy_size.begin(), w.proxy_size.end(), [](std::uint64_t v) { return v != 0; })) {
                streaming::TargetPackages p;
                p.target = streaming::PackageTarget::Proxy;
                p.chunks.assign(w.item.size(), streaming::PackageEntry{});
                for (std::size_t k = 0; k < w.item.size(); ++k) {
                    if (w.item[k] < 0 || w.proxy_size[k] == 0) continue;
                    const std::size_t i = static_cast<std::size_t>(w.item[k]);
                    const PackDecl& d = packs.packs[static_cast<std::size_t>(a.pack_of[i])];
                    std::uint64_t stored = w.proxy_size[k];
                    if (const auto c = d.compression.find("chunk"); c != d.compression.end() && c->second == Compression::Deflate) {
                        std::vector<std::uint8_t> plain;
                        if (const std::string from = platform::join(root, items[i].sources.back()); !platform::read_file(from, plain)) return cannot_read(from, error, items[i].sources.back());
                        std::vector<std::uint8_t>& z = deflated[w.proxy_hash[k].hex()];
                        z = assets::zlib_deflate(plain);
                        stored = z.size();
                    }
                    if (d.encrypted) stored += 16;
                    std::memcpy(p.chunks[k].sha256, w.proxy_hash[k].bytes.data(), 32);
                    p.chunks[k].stored = stored;
                }
                targets.push_back(std::move(p));
            }
            if (!streaming::index_with_packages(w.index, targets, bytes, error)) { error = "world " + w.name + ": " + error; return false; }
        }
        if (!platform::write_file(w.index_source, bytes)) { error = "cannot write " + w.index_source; return false; }
        const std::string shipped = "streaming/" + w.name + "/world.jageworld";
        const auto doc = std::find_if(items.begin(), items.end(), [&](const PackItem& it) { return it.key == "document:" + w.name; });
        if (doc == items.end()) { error = "world " + w.name + " has no document item"; return false; }
        doc->files.push_back(shipped);
        doc->sources.push_back(relative_to(root, w.index_source));
        doc->bytes += bytes.size();
        if (!w.far_source.empty()) {
            doc->files.push_back("streaming/" + w.name + "/" + std::string(streaming::kFarTerrainFile));
            doc->sources.push_back(relative_to(root, w.far_source));
            doc->bytes += w.far_size;
        }
#if defined(JAGE_BUILD_TERRAIN)
        if (!w.terrain_layers_source.empty()) {
            doc->files.push_back("streaming/" + w.name + "/" + std::string(terrain::kTerrainLayersFile));
            doc->sources.push_back(relative_to(root, w.terrain_layers_source));
            doc->bytes += w.terrain_layers_size;
            for (const std::string& brel : w.terrain_layer_blobs) {
                if (std::find(doc->files.begin(), doc->files.end(), brel) != doc->files.end()) continue;
                doc->files.push_back(brel);
                doc->sources.push_back(brel);
                platform::FileInfo fi;
                if (platform::stat(platform::join(root, brel), fi)) doc->bytes += fi.size;
            }
        }
#endif
        Object entry{{"name", Value(w.name)}, {"index", Value(shipped)}};
        entry.emplace_back("target", Value(std::string(streaming::target_name(w.server ? streaming::PackageTarget::Server : streaming::PackageTarget::Client))));
        listed.emplace_back(std::move(entry));
    }
    return true;
}

// the shipped project.json as a census reads it: player.android_graphics_classes only chooses the packs and forms made from the census
bool census_project_hash(const std::vector<PackItem>& items, std::string_view root, std::string& hash, std::string& error) {
    const auto it = std::ranges::find(items, std::string("file:project.json"), &PackItem::key);
    if (it == items.end() || it->sources.empty()) return true;
    const std::string file = platform::join(root, it->sources.front());
    std::string text;
    Value doc;
    core::json::ParseError pe;
    if (!platform::read_text(file, text)) return cannot_read(file, error);
    if (!core::json::parse(text, doc, pe)) { error = file + ": " + pe.message; return false; }
    if (Value* settings = doc.find("settings"); settings != nullptr && settings->type() == Type::Object)
        if (Value* player = settings->find("player"); player != nullptr && player->type() == Type::Object) player->erase("android_graphics_classes");
    hash = core::sha256(core::json::write(doc)).hex();
    return true;
}

}  // namespace

bool find_runtime(std::string_view engine_root, std::string_view platform_name, std::string& runtime, std::string& error) { return find_runtime(engine_root, platform_name, {}, {}, runtime, error); }

bool find_runtime(std::string_view engine_root, std::string_view platform_name, std::string_view variant, std::string& runtime, std::string& error) {
    return find_runtime(engine_root, platform_name, variant, {}, runtime, error);
}

bool find_runtime(std::string_view engine_root, std::string_view platform_name, std::string_view variant, std::string_view abi, std::string& runtime, std::string& error) {
    const std::string player = platform::join(std::string(engine_root), "player");
    std::vector<std::string> candidates{"runtime"};
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(platform::join(player, "runtimes"), entries)) {
        std::vector<std::string> names;
        for (const platform::FileInfo& e : entries) if (e.directory) names.push_back(e.name);
        std::sort(names.begin(), names.end());
        for (const std::string& n : names) candidates.push_back("runtimes/" + n);
    }
    std::vector<std::string> matches, found;
    for (const std::string& rel : candidates) {
        Value rt;
        std::string ignored;
        if (!read_json(platform::join(platform::join(player, rel), "runtime.json"), rt, ignored)) continue;
        const Value* p = rt.find("platform");
        const std::string name = p != nullptr ? p->as_string() : std::string();
        const std::string kind = detail::string_or_empty(rt, "variant");
        const std::string rt_abi = detail::string_or_empty(rt, "abi");
        if (name == platform_name && kind == variant && (abi.empty() || rt_abi == abi)) matches.push_back(rel);
        else found.push_back((name.empty() ? std::string("no platform") : name) + (kind.empty() ? std::string() : " " + kind) + (rt_abi.empty() ? std::string() : " " + rt_abi) + " (player/" + rel + ")");
    }
    const std::string wanted = std::string(platform_name) + (variant.empty() ? std::string() : " " + std::string(variant)) + (abi.empty() ? std::string() : " " + std::string(abi));
    if (matches.size() == 1) { runtime = platform::join(player, matches[0]); return true; }
    if (matches.size() > 1) {
        error = "several player runtimes for " + wanted + " in " + player + ":";
        for (const std::string& m : matches) error += " player/" + m;
        error += "; pass --runtime with the one to build with";
        return false;
    }
    std::string list;
    for (const std::string& f : found) list += (list.empty() ? "" : ", ") + f;
    error = "no player runtime for " + wanted + " in " + player + (list.empty() ? std::string(" (none at all)") : " (found " + list + ")");
    // only a build tree can make one; a person with an installed engine installs a package
    if (platform::exists(platform::join(std::string(engine_root), "CMakeCache.txt")))
        error += "; build that platform's preset's jage_player_runtime and name its folder with JAGE_PLAYER_RUNTIMES, or pass --runtime";
    return false;
}

namespace detail {

std::string runtime_remedy(std::string_view engine_root, std::string_view platform_name, std::string tree_step) {
    if (platform::exists(platform::join(std::string(engine_root), "CMakeCache.txt"))) return tree_step;
    return "install the platform again with jage export install " + std::string(platform_name);
}

std::string runtime_rebuild_hint(const std::string& dir, std::string_view engine_root, std::string_view platform_name) {
    const std::string engine = platform::normalize(engine_root), commit(core::build_commit());
    const bool own = dir == platform::join(engine, "player/runtime"), beside = dir.starts_with(platform::join(engine, "player/runtimes") + "/");
    if (!platform::exists(platform::join(engine, "CMakeCache.txt")))
        return own || beside ? "the files of this JAGE are of two versions: install JAGE again into a new folder"
                             : "leave out --runtime, so that the build takes the player of this JAGE, or " + runtime_remedy(engine, platform_name, {});
    if (own) return "build it again: cmake --build " + engine + " --target jage_player_runtime";
    const std::string build = "jage_player_runtime at commit " + commit + " (cmake --build --preset <its preset> --target jage_player_runtime)";
    if (beside) return "build that platform's " + build + ", then cmake --build " + engine + " --target jage_player_runtimes";
    return "build that platform's " + build + " and pass its player/runtime with --runtime";
}

std::vector<std::string> census_other_scenes(const scene::Project& project, bool development) {
    std::vector<std::string> out;
    for (const scene::DocumentEntry& doc : project.documents()) {
        if (doc.kind == "scene" && !doc.boot && !doc.persistent && shipped(doc, development)) out.push_back(doc.name);
    }
    return out;
}

static bool shipping_paths(std::string_view project_root, std::vector<std::string>& out_rel_paths, std::string& error, bool development, bool omitted_graphs, LoadUses* recording = nullptr) {
    out_rel_paths.clear();
    const std::string root = platform::normalize(project_root);
    scene::Project p;
    if (!p.open(root, error)) return false;
    if (!validate_document_shipping(p, error)) return false;
    if (omitted_graphs) {
        const auto* build = p.settings().find("build");
        if ((!build || !build->find("include_shaders")) && left_out_scenes(p, development).empty()) return true;
    }
    ProjectBounds bounds(p);
    assets::Database db(p.resolved_root());
    if (!db.open()) {
        error = db.package_refusal();
        if (error.empty()) error = "the asset database of " + root + " did not open";
        return false;
    }
    if (omitted_graphs || recording) db.ensure_indexed();
    else {
        db.set_listing(assets::Listing::Refuse);
        if (std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) {
            error = std::move(refusal);
            return false;
        }
        db.scan();
    }
    const auto resolve = asset_resolver(db);
    Value globals;
    if (const std::string file = platform::join(root, renderer::kShaderGlobalsFile); platform::exists(file)) {
        if (!read_json(file, globals, error)) return false;
    }
    std::vector<std::string> shipped_json_files, dev_excluded_json_files, plain_unshipped_json_files;
    const scene::LeftOutFiles left_out = left_out_scenes(p, development);
    for (const scene::DocumentEntry& d : p.documents()) {
        std::vector<std::string> files;
        if (bounds.keeps(d.path) && !list_files(platform::join(root, d.path), "", files, error, &bounds, d.path)) return false;
        if (shipped(d, development)) take_left_out(files, d.path, left_out);
        const bool world = d.kind == "world";
        if (!shipped(d, development)) {
            auto& bucket = d.ship_development ? dev_excluded_json_files : plain_unshipped_json_files;
            for (const std::string& f : files)
                if (f.ends_with(".json")) bucket.push_back(platform::join(platform::join(root, d.path), f));
            continue;
        }
        for (const std::string& f : files) {
            if (world && (f.starts_with("chunks/") || f.starts_with("hlod/"))) continue;
            if (f.ends_with(".json")) shipped_json_files.push_back(platform::join(platform::join(root, d.path), f));
        }
        if (!world) continue;
        std::vector<platform::FileInfo> chunks;
        const std::string chunks_dir = platform::join(platform::join(root, d.path), "chunks");
        if (!platform::list_if_there(chunks_dir, chunks)) { error = "cannot read the folder " + chunks_dir + " to its end"; return false; }
        std::sort(chunks.begin(), chunks.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& ch : chunks) {
            if (!ch.directory || ch.name.empty() || ch.name[0] == '.') continue;
            const std::string folder = d.path + "/chunks/" + ch.name;
            std::vector<std::string> chunk_files;
            if (bounds.keeps(folder) && !list_files(platform::join(root, folder), "", chunk_files, error, &bounds, folder)) return false;
            for (const std::string& f : chunk_files)
                if (f.ends_with(".json")) shipped_json_files.push_back(platform::join(platform::join(root, folder), f));
        }
    }
    ExcludedAssetsResult excluded;
    std::vector<std::string> warnings;
    if (!compute_excluded_assets(root, p, bounds, db, resolve, globals, "desktop",
                                             shipped_json_files, dev_excluded_json_files, plain_unshipped_json_files,
                                             excluded, error, omitted_graphs ? GraphCollection::Play : GraphCollection::Ignore, false, warnings, recording, recording != nullptr)) return false;
    if (recording) return true;
    if (omitted_graphs) {
        for (const auto& path : excluded.excluded_paths)
            if (path.ends_with(".shadergraph.json")) out_rel_paths.push_back(path);
        return true;
    }
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        if (excluded.excluded_asset[i]) continue;
        const assets::AssetRecord& r = db.records()[i];
        if (!r.path.ends_with(".material.json")) continue;
        if (!bounds.keeps("assets/" + r.path)) continue;
        out_rel_paths.push_back(r.path);
    }
    if (const std::string outside = bounds.error(); !outside.empty()) {
        error = outside;
        return false;
    }
    std::sort(out_rel_paths.begin(), out_rel_paths.end());
    out_rel_paths.erase(std::unique(out_rel_paths.begin(), out_rel_paths.end()), out_rel_paths.end());
    return true;
}

bool collect_shipped_materials(std::string_view project_root, std::vector<std::string>& out_rel_paths, std::string& error, bool development) {
    return shipping_paths(project_root, out_rel_paths, error, development, false);
}
}  // namespace detail

bool write_recorded_loads(std::string_view project, std::span<const std::string> paths, std::string_view output, std::string& error) {
    detail::LoadUses listed;
    std::vector<std::string> materials;
    if (!detail::shipping_paths(project, materials, error, false, false, &listed)) return false;
    Array names;
    for (const auto& path : std::set<std::string>(paths.begin(), paths.end())) {
        std::string folded, reason;
        if (!platform::fold_relative(path, folded, reason) || folded != path) { error = "recorded asset lies outside the project"; return false; }
        const auto it = listed.items.find("asset:" + path);
        if (it == listed.items.end() || it->second.users.empty()) names.emplace_back("assets/" + path);
    }
    if (platform::write_text(output, core::json::write_line(Value(std::move(names))))) return true;
    error = "cannot write --record-loads " + std::string(output);
    return false;
}

std::shared_ptr<const renderer::ProjectShaders> read_project_shaders(const assets::Manifest& manifest, const platform::ResolvedRoot& root, const scene::LeftOutFiles* census) {
    auto result = std::make_shared<renderer::ProjectShaders>();
    result->omitted = manifest.omitted_shaders();
    const auto& entries = manifest.entries();
    if (std::none_of(entries.begin(), entries.end(), [](const auto& e) { return !e.missing && e.path.ends_with(".shadergraph.json"); })) return result;

    std::string file, error;
    std::vector<std::string> omitted;
    if (!census && platform::read_only_root(root.as_given()).empty() && !detail::shipping_paths(root.as_given(), omitted, error, false, true))
        core::emit(core::Severity::Warning, "build", "Cannot check which graphs ship: " + error);
    const std::string dir = platform::join(root.as_given(), "assets");
    const auto guids = std::make_shared<const renderer::GraphGuidMap>(renderer::graph_guid_map(manifest, dir));
    for (const auto& entry : entries) {
        if (entry.missing || !entry.path.ends_with(".shadergraph.json") || !assets::project_file(root, entry.path, file, error)) continue;
        auto source = std::make_shared<renderer::GraphMaterialSource>();
        source->assets_dir = dir;
        source->guids = guids;
        source->by_name = true;
        if (!source->load(file, error) || source->graph.kind != shadergraph::GraphKind::Shader || source->graph.name.empty()) continue;
        const std::string name = renderer::graph_menu_name(source->graph);
        if (census && census->has("assets/" + entry.path)) {
            result->omitted.emplace(name, entry.path);
            continue;
        }
        const bool included = !std::binary_search(omitted.begin(), omitted.end(), entry.path);
        auto& slot = result->graphs[name];
        if (slot.reference.empty() || entry.path < slot.reference) slot = {entry.path, std::move(source), included};
    }
    return result;
}

std::vector<MaterialShaderIssue> material_shader_issues(const scene::Project& project, assets::Database& db, const std::atomic<bool>* stop) {
    const auto missing = missing_shaders(db, stop);
    if (missing.empty()) return {};
    ProjectBounds bounds(project);
    const auto resolve = asset_resolver(db);
    std::vector<std::set<std::string>> regions(db.records().size());
    std::vector<MaterialShaderIssue> unread;
    const scene::LeftOutFiles left_out = left_out_scenes(project, false);
    for (const auto& d : project.documents()) {
        if (stop != nullptr && stop->load(std::memory_order_acquire)) return {};
        if (!shipped(d, false) || !bounds.keeps(d.path)) continue;
        const auto dir = platform::join(project.folder(), d.path);
        std::vector<std::string> files, docs;
        if (std::string why; !list_files(dir, "", files, why, &bounds, d.path)) unread.push_back({why + ", so the shaders its materials name are not known", true});
        take_left_out(files, d.path, left_out);
        for (const auto& file : files)
            if (file.ends_with(".json") && !(d.kind == "world" && file.starts_with("hlod/"))) docs.push_back(platform::join(dir, file));
        reach_assets(db, resolve, regions, d.name, docs, [](const Value&, const auto&, const auto&, std::string_view) {});
    }
    std::vector<MaterialShaderIssue> issues = std::move(unread);
    for (const auto& [index, message] : missing) issues.push_back({message, !regions[index].empty()});
    return issues;
}

bool collect_items(std::string_view project, std::vector<PackItem>& items, std::vector<std::string>& warnings, std::string& error, BuildResult* stats, DerivedSources* derived, bool development) {
    Collected c;
    if (!collect(project, c, warnings, error, stats, false, renderer::kBindTextureProfile, "desktop", "desktop", nullptr, development)) return false;
    items = std::move(c.items);
    if (derived != nullptr) *derived = std::move(c.derived);
    return true;
}

bool parse_hex_hash(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto [p, ec] = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, out.bytes[i], 16);
        if (ec != std::errc() || p != hex.data() + i * 2 + 2) return false;
    }
    return true;
}

bool parse_derived_path_key(std::string_view rel, core::Sha256& out) {
    constexpr std::string_view kPrefix = "cache/derived/";
    if (rel.size() != kPrefix.size() + 2 + 1 + 64 || !rel.starts_with(kPrefix) || rel[kPrefix.size() + 2] != '/') return false;
    const std::string_view shard = rel.substr(kPrefix.size(), 2);
    const std::string_view hex = rel.substr(kPrefix.size() + 3);
    return hex.compare(0, 2, shard) == 0 && parse_hex_hash(hex, out);
}

namespace {
// Fills the key slot of every runtime's player in its copy in memory; the engine's own file stays as it is.
bool give_players_the_key(std::vector<OutFile>& files, const ExportJob& job, std::size_t players, const std::string& public_hex, std::string& error) {
    std::size_t given = 0;
    for (OutFile& f : files) {
        if (!job.is_player(f)) continue;
        const std::string from = f.source.empty() ? f.path : f.source;
        if (!f.source.empty() && !platform::read_file(f.source, f.bytes)) return cannot_read(f.source, error);
        if (!write_player_key(f.bytes, public_hex, error)) { error = "the player " + from + " takes no release key: " + error; return false; }
        f.source.clear();
        ++given;
    }
    if (given == players) return true;
    error = "the game's release key goes into " + std::to_string(players) + " player" + (players == 1 ? "" : "s") + ", and the runtime files hold " + std::to_string(given);
    return false;
}
bool shader_source(std::string_view path) {
    std::string ext(platform::extension(path));
    for (char& ch : ext) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return ext == ".slang" || ext == ".slangh" || ext == ".hlsl" || ext == ".hlsli" || ext == ".metal" || ext == ".msl";
}
bool engine_shader(std::string_view rel) noexcept { return rel.starts_with("shaders/") || rel.starts_with("shader-dependencies/"); }

constexpr std::string_view kFunctionInfo = ".jagefn";  // what a client gets of a custom function's file
bool function_info(const std::string& path, std::vector<std::uint8_t>& bytes, std::string& error) {
    std::string text;
    if (!platform::read_utf8_text(path, text, error)) return false;
    const std::string info = shadergraph::function_metadata(text);
    bytes.assign(info.begin(), info.end());
    return true;
}

constexpr const char* kEngineShaders = "cache/shaders/engine-shaders.json";  // the engine's shader files a client was made of and leaves out

}  // namespace

namespace {
std::mutex& after_collect_mutex() { static auto* m = new std::mutex; return *m; }
std::function<void()>& after_collect_hook_slot() { static auto* fn = new std::function<void()>; return *fn; }
void run_after_collect_hook() {
    std::function<void()> fn;
    {
        const std::lock_guard lock(after_collect_mutex());
        fn = after_collect_hook_slot();
    }
    if (fn) fn();
}
}  // namespace

void detail::set_after_collect_hook(std::function<void()> hook) {
    const std::lock_guard lock(after_collect_mutex());
    after_collect_hook_slot() = std::move(hook);
}

namespace {
enum class StoreSection { Settings, Ids, Nested };

bool public_store_settings(const Value& value, std::string& error, StoreSection section = StoreSection::Nested) {
    if (value.type() == Type::Array) {
        for (const auto& entry : value.as_array())
            if (!public_store_settings(entry, error)) return false;
    }
    if (value.type() != Type::Object) return true;
    for (const auto& [key, entry] : value.as_object()) {
        if (section == StoreSection::Ids && entry.type() == Type::String) continue;
        std::string folded;
        for (char c : key) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c >= 'a' && c <= 'z') folded.push_back(c);
        }
        for (const auto word : {"secret", "password", "passphrase", "credential", "token", "privatekey", "apikey", "signingkey", "accesskey"}) {
            if (folded.contains(word)) {
                error = "project.json stores is public and cannot contain " + key;
                return false;
            }
        }
        const bool ids = section == StoreSection::Settings && (key == "achievements" || key == "stats" || key == "entitlements");
        if (!public_store_settings(entry, error, ids ? StoreSection::Ids : StoreSection::Nested)) return false;
    }
    return true;
}

bool build_project_once(const BuildOptions& o, BuildResult& result, std::string& error, bool& retry_for_file_step) {
    retry_for_file_step = false;
    result = BuildResult{};
    std::string table_text, table_device;
    if (!o.device_table.empty()) {
        rhi::DeviceTable table;
        if (!rhi::census_device_table(o.device_table, table, error)) return false;
        table_text = rhi::device_tables_text(std::span(&table, 1));
        table_device = table.capabilities.device_name;
    }
    if (o.reblock && o.base.empty()) { error = "--reblock needs --base <build|index> for the download estimate"; return false; }
    ChunkIndex block_base;
    if (!o.base.empty()) {
        if (platform::absolute_path(o.base) == platform::absolute_path(o.out)) { error = "the release and build folders must differ"; return false; }
        std::string reason;
        if (!o.reblock && !detail::release_order(o.base, block_base, reason)) {
            result.warnings.push_back("forming new blocks because the order in " + o.base + " could not be read: " + reason);
            block_base = {};
        }
    }
    // the platform's exporter owns its steps (manual 28, "Exporters"); what it needs is checked before anything is written
    // a platform the engine does not build comes from the plug-in of its installed, verified export package
    const Exporter* exporter = exporter_for(o.platform, error);
    if (exporter == nullptr) return false;
    if (!check_exporter_options(*exporter, o, error)) return false;
    if (o.server && !exporter->server()) {
        std::string servers;
        for (const Exporter* e : exporters()) if (e->server()) servers += (servers.empty() ? "" : ", ") + std::string(e->name());
        if (const std::size_t at = servers.rfind(", "); at != std::string::npos) servers.replace(at, 2, " or ");
        error = "a server build is for " + servers + "; " + std::string(detail::article(exporter->display_name())) + " " + std::string(exporter->display_name()) + " build is a client";
        return false;
    }
    ExportInput input;
    input.options = &o;
    input.project = platform::normalize(o.project);
    input.out = platform::normalize(o.out);
    const std::unique_ptr<ExportJob> job = exporter->start(input);
    const bool checked = job->check_options(error);
    result.device = job->chosen_device();
    if (!checked) return false;
    if (o.out.empty()) { error = "no --out folder"; return false; }
    if (o.release && o.development) {
        error = "--release and --development exclude each other: a build asserted with --release never answers Application.IsDebugBuild true; a development build for a release-keyed player is signed with the release key without --release";
        return false;
    }
    if (o.coreclr && !o.development) { error = "--coreclr ships the game's C# as IL on CoreCLR, which only a development build does: add --development"; return false; }
    if (!o.run_arguments.empty() && !exporter->launches(o)) { error = "the arguments after -- go to the app --launch starts, and this build launches nothing"; return false; }
    const std::string root = platform::normalize(o.project);
    const std::string out = platform::normalize(o.out);
    if (!o.shaders_only && !out_folder_allowed(root, out, error)) return false;
    const auto revision = o.development ? detail::project_revision(root) : detail::ProjectRevision{};
    // the symbols stay out of the build, kept per build id for crash reports
    const std::string symbols_dir = o.symbols.empty() ? platform::join(std::string(platform::parent_path(out)), "symbols") : platform::normalize(o.symbols);
    if (!platform::confinement_admits_write(out, error) || !platform::confinement_admits_write(symbols_dir, error)) return false;
    // the runtime: named, or the engine's player runtimes whose runtime.json names the platform (and ABI for multi-ABI targets)
    std::vector<std::string> named_runtimes, package_runtimes;
    if (!o.runtime.empty()) named_runtimes.push_back(o.runtime);
    named_runtimes.insert(named_runtimes.end(), o.runtimes.begin(), o.runtimes.end());
    if (!job->multi_runtime() && named_runtimes.size() > 1) {
        error = "--runtime was given " + std::to_string(named_runtimes.size()) + " times, and " + o.platform + " builds take one runtime";
        return false;
    }
    const std::string variant = job->runtime_variant();
    if (named_runtimes.empty()) {
        if (job->multi_runtime()) {
            Value proj_json;
            std::string ignored;
            const Value* proj_settings = read_json(platform::join(root, "project.json"), proj_json, ignored) ? proj_json.find("settings") : nullptr;
            const std::vector<std::string> want_abis = job->wanted_abis(proj_settings);
            Array export_pkgs;
            for (const std::string& abi : want_abis) {
                std::string found;
                if (find_runtime(engine_root_directory(), o.platform, variant, abi, found, error)) {
                    named_runtimes.push_back(std::move(found));
                    continue;
                }
                if (error.starts_with("several")) return false;
                InstalledExport package;
                bool installed = false;
                const std::string engine_error = error;
                const std::string pkg_key = o.platform + "-" + abi;
                std::string why;
                if (!installed_runtime({}, pkg_key, package, installed, error) && (installed || !core::fetch_engine_part(pkg_key, why) || !installed_runtime({}, pkg_key, package, installed, error))) {
                    if (installed) return false;
                    if (!why.empty()) { error = why; return false; }
                    // a single-ABI build may still take an unsuffixed export package whose runtime.json matches this ABI
                    if (want_abis.size() == 1 && installed_runtime({}, o.platform, package, installed, error)) {
                        Value pkg_rt;
                        std::string rt_err;
                        const std::string pkg_abi = read_json(platform::join(package.runtime, "runtime.json"), pkg_rt, rt_err) ? detail::string_or_empty(pkg_rt, "abi") : std::string();
                        if (!pkg_abi.empty() && pkg_abi != abi) {
                            error = "the installed export package of " + o.platform + " is for ABI " + pkg_abi + ", not " + abi;
                            return false;
                        }
                    } else {
                        if (!installed) error = engine_error + "; install its export package (jage export install " + pkg_key + "), none is installed in " + export_home();
                        return false;
                    }
                }
                named_runtimes.push_back(package.runtime);
                package_runtimes.push_back(platform::normalize(package.runtime));
                export_pkgs.emplace_back(Object{{"platform", Value(package.manifest.platform)}, {"engine", Value(package.manifest.engine_version + "+" + package.manifest.engine_commit)},
                                                {"class", Value(package.manifest.access)}, {"signing", Value(package.signing)}, {"folder", Value(package.folder)}});
                result.report_lines.push_back("  runtime from the export package " + package.manifest.platform + " " + package.manifest.engine_version + "+" + package.manifest.engine_commit + " (" +
                                              package.manifest.access + ", " + vouched_by(package.signing) + ") in " + package.folder);
            }
            if (export_pkgs.size() == 1) result.report.emplace_back("export_package", std::move(export_pkgs[0]));
            else if (export_pkgs.size() > 1) result.report.emplace_back("export_packages", Value(std::move(export_pkgs)));
        } else {
            std::string found, why;
            InstalledExport package;
            bool installed = false, exported = false;
            if (!find_runtime(engine_root_directory(), o.platform, variant, found, error)) {
                // none in the engine's folder: the export package installed for this user and engine version, verified again
                if (error.starts_with("several")) return false;
                const std::string engine_error = error;
                exported = installed_runtime({}, o.platform, package, installed, error);
                // a release brings the players of devices, none for the simulator
                const bool released = o.platform != host_platform() && (variant.empty() || variant == "iphoneos");
                if (!exported && !installed && released && core::fetch_engine_part(o.platform, why)) exported = installed_runtime({}, o.platform, package, installed, error);
                if (!exported && installed) return false;
                // else this system's own runtime, a part of the engine
                if (!exported && !(o.platform == host_platform() && core::fetch_engine_part(kPartPlayer, why) && find_runtime(engine_root_directory(), o.platform, variant, found, error))) {
                    error = !why.empty() ? why : engine_error + "; install its export package (jage export install), none is installed in " + export_home();
                    return false;
                }
            }
            if (exported) {
                found = package.runtime;
                package_runtimes.push_back(platform::normalize(package.runtime));
                result.report.emplace_back("export_package", Value(Object{{"platform", Value(package.manifest.platform)}, {"engine", Value(package.manifest.engine_version + "+" + package.manifest.engine_commit)},
                                                                          {"class", Value(package.manifest.access)}, {"signing", Value(package.signing)}, {"folder", Value(package.folder)}}));
                result.report_lines.push_back("  runtime from the export package " + package.manifest.platform + " " + package.manifest.engine_version + "+" + package.manifest.engine_commit + " (" +
                                              package.manifest.access + ", " + vouched_by(package.signing) + ") in " + package.folder);
            }
            named_runtimes.push_back(std::move(found));
        }
    }
    input.runtimes.clear();
    input.runtimes.reserve(named_runtimes.size());
    for (const std::string& raw : named_runtimes) {
        const std::string dir = platform::normalize(raw);
        Value rt_json;
        if (!read_json(platform::join(dir, "runtime.json"), rt_json, error)) { error = "no player runtime at " + dir + " (" + error + "); build the target jage_player_runtime or pass --runtime"; return false; }
        const Value* rt_platform = rt_json.find("platform");
        if (rt_platform == nullptr || rt_platform->as_string() != o.platform) {
            error = "the runtime at " + dir + " is for " + (rt_platform == nullptr ? std::string("no platform") : rt_platform->as_string()) + "; pass --runtime with a " + o.platform + " runtime";
            return false;
        }
        if (const std::string kind = detail::string_or_empty(rt_json, "variant"); kind != variant) {
            error = "the runtime at " + dir + " is the " + o.platform + (kind.empty() ? std::string(" runtime without a variant") : " " + kind + " runtime") + ", and this build takes the " + (variant.empty() ? std::string("one without a variant") : variant + " one");
            return false;
        }
        input.runtimes.push_back(ExportRuntime{detail::string_or_empty(rt_json, "abi"), dir, std::move(rt_json)});
    }
    const std::string& runtime = input.runtimes[0].dir;
    const Value& rt = input.runtimes[0].json;
    const std::string base_commit = detail::string_or_empty(rt, "commit");
    const std::string base_version = detail::string_or_empty(rt, "version");
    for (std::size_t i = 1; i < input.runtimes.size(); ++i) {
        const ExportRuntime& ert = input.runtimes[i];
        const std::string c = detail::string_or_empty(ert.json, "commit");
        const std::string ver = detail::string_or_empty(ert.json, "version");
        if (c != base_commit || ver != base_version) {
            error = "the runtimes at " + runtime + " (" + (base_version.empty() ? std::string("unversioned") : base_version) + "+" + (base_commit.empty() ? std::string("unknown") : base_commit) +
                    ") and " + ert.dir + " (" + (ver.empty() ? std::string("unversioned") : ver) + "+" + (c.empty() ? std::string("unknown") : c) +
                    ") were built from different engine commits or versions: " + detail::runtime_remedy(engine_root_directory(), o.platform, "build every ABI's runtime from one checkout");
            return false;
        }
    }
    // a runtime of another engine commit or version asks for shaders and code this jage does not make (manual 28, "The runtime"); an export package is bound by its own manifest
    for (const ExportRuntime& ert : input.runtimes)
        if (std::ranges::find(package_runtimes, ert.dir) == package_runtimes.end()) {
            const std::string theirs = runtime_engine_name(ert.json), ours = std::string(core::version_name()) + "+" + core::engine_key();
            if (theirs != ours) {
                error = "the runtime at " + ert.dir + " was built from engine " + theirs + ", this jage is " + ours + ": its player would not match the shaders and code this build makes; " +
                        detail::runtime_rebuild_hint(ert.dir, engine_root_directory(), o.platform);
                return false;
            }
        }
    // the key this build signs with: the one given, else for a release the project's own, which it makes once (manual 28, "A game's own release key"), else the development key
    SigningKey signing = SigningKey::development();
    std::string seed = o.signing_key;
    const platform::WipeOnExit wipe_seed(seed), wipe_signing(signing.seed.data(), signing.seed.size());
    bool release = !seed.empty() || platform::get_env("JAGE_BUILD_SIGNING_KEY", seed);
    if (release && !SigningKey::from_hex(seed, signing)) { error = "the signing key is 64 hex digits (an Ed25519 seed)"; return false; }
    // a player configured with a key trusts that one; every other one takes this build's key into its slot
    for (const ExportRuntime& ert : input.runtimes) {
        const Value* key = ert.json.find("manifest_key");
        if (key != nullptr && key->type() != Type::String) {
            error = "manifest_key in " + ert.dir + "/runtime.json must be a string";
            return false;
        }
    }
    const auto baked = [](const ExportRuntime& r) { return detail::string_or_empty(r.json, "manifest_key"); };
    const std::string baked_key = baked(input.runtimes[0]);
    for (const ExportRuntime& ert : input.runtimes)
        if (baked(ert) != baked_key) { error = "the runtimes at " + runtime + " and " + ert.dir + " trust different keys: " + detail::runtime_remedy(engine_root_directory(), o.platform, "build every ABI's runtime with one JAGE_RELEASE_PUBLIC_KEY"); return false; }
    const bool own_key = o.release && !release && baked_key.empty();
    if (release && signing.seed == SigningKey::development().seed) release = false;
    if (o.release && !release && !own_key) { error = "a release build refuses the development key: set JAGE_BUILD_SIGNING_KEY" + (baked_key.empty() ? std::string(", or leave it out for the project's own key") : " to the seed of " + baked_key); return false; }
    input.runtime = runtime;
    input.runtime_json = &rt;
    input.release_key = release || own_key;
    job->set_input(input);
    if (!job->check_runtime(error)) return false;
    // the census and the runtime must describe the same library
    for (const ExportRuntime& ert : input.runtimes) {
        std::string f;
        if (!differing_library_file(ert.dir, f, error)) return false;
        if (!f.empty()) {
            error = "the runtime at " + ert.dir + " carries " + f + " unlike this engine's " + (f.starts_with("shaders/") ? "shader library " + shaders::engine_library_path() : "shader dependencies " + shaders::dependency_library_path()) +
                    ": its player would ask for shaders under keys this build does not make; rebuild that preset's jage_player_runtime";
            return false;
        }
    }
    // the platform's family: a mobile one's player draws with the low renderer keys the project leaves unset (manual 15, "Platform families")
    if (const Value* fam = rt.find("family"); fam != nullptr && !fam->as_string().empty()) result.family = fam->as_string();
    // a runtime whose player carries no shader compiler: the build precompiles the game's shaders
    const bool precompiled_shaders = rt.find("shaders") != nullptr && rt.find("shaders")->as_string() == "precompiled";
    // whether its player draws is the runtime's word; where it does, the census needs this platform and a graphics device, said before anything is written
    detail::CensusPlan census_plan = detail::CensusPlan::None;
    const CensusTraits census_traits = exporter->census(host_platform());
    if (precompiled_shaders && !o.server) {
        const std::string graphics = rt.find("graphics") != nullptr ? rt.find("graphics")->as_string() : std::string();
        const bool device = graphics == "none" || (o.platform != host_platform() && !census_traits.retarget) || !o.device_table.empty() || detail::graphics_device_present();
        if (!detail::census_plan(o.platform, census_traits, graphics, host_platform(), device, census_plan, error)) return false;
        if (!o.device_table.empty() && census_plan != detail::CensusPlan::None) result.warnings.push_back("no graphics device played this census: the shaders follow the table of " + table_device);
        result.player_draws = census_plan != detail::CensusPlan::None;
        // the exporter's shader step finds its tools here (a Metal client's toolchain, manual 28, "Metal libraries")
        if (!job->prepare_shaders(census_plan == detail::CensusPlan::Play, graphics, result, error)) return false;
    }
    shaders::Target retarget = shaders::Target::Spirv;
    rhi::TargetLimits retarget_limits = rhi::TargetLimits::None;
    if (census_plan == detail::CensusPlan::Retarget) {
        if (!detail::retarget_of(census_traits, retarget, retarget_limits, error)) return false;
        if (std::string lacks; !shaders::target_compiles(retarget, lacks)) { error = std::string(detail::article(o.platform)) + " " + o.platform + " client's shaders do not compile on this " + host_platform() + " host: " + lacks; return false; }
    }
    // the locked packages are checked whenever the build signs for release: --release, a release key, or a product keystore
    const bool keystore = std::ranges::any_of(o.exporter_options, [](const auto& x) { return x.first == "keystore" && !x.second.empty(); });
    if ((o.release || release || keystore) && !check_release_packages(root, error)) return false;
    // the closure's packages (manual 45, "In a build"): one that names its platforms builds for those only
    std::vector<assets::GamePackage> closure;
    if (!assets::read_packages(root, closure, error)) return false;
    for (const assets::GamePackage& p : closure)
        if (!p.platforms.empty() && std::ranges::find(p.platforms, o.platform) == p.platforms.end()) {
            std::string named;
            for (const std::string& x : p.platforms) named += (named.empty() ? "" : ", ") + x;
            error = "package " + p.name + " " + p.version + " runs on " + named + " (its platforms), not on " + o.platform + ": a build for " + o.platform + " cannot hold it";
            return false;
        }
    if (!assets::packages_have_modules(closure, assets::running_engine_modules(), "this engine " + std::string(core::version_string()), error)) return false;
    for (const ExportRuntime& ert : input.runtimes) {
        std::vector<std::string> absent;
        const std::vector<assets::EngineModule> held = runtime_modules(ert.json, o.server, absent);
        std::vector<assets::GamePackage> asked;
        for (const assets::GamePackage& p : closure)
            if (std::ranges::find(absent, p.name) == absent.end()) asked.push_back(p);
        if (!assets::packages_have_modules(asked, held, "the player at " + ert.dir, error)) return false;
    }
    const bool il = o.server || o.coreclr;
    if (!baked_key.empty() && signing.public_hex() != baked_key) {
        error = "the runtime at " + runtime + " trusts the manifest key " + baked_key + ", this build signs with " + signing.public_hex() + ": sign with the key this player trusts, or " +
                detail::runtime_remedy(engine_root_directory(), o.platform, "configure the runtime with JAGE_RELEASE_PUBLIC_KEY=" + signing.public_hex());
        return false;
    }
    const std::string engine = std::string(core::version_name()) + "+" + (!base_commit.empty() ? base_commit : std::string("unknown"));

    scene::Project project;
    scene::FileStepSnapshot file_step_snap;
    if (!scene::begin_project_read(root, file_step_snap, error)) return false;
    bool file_step_committed = false;
    struct FileStepReadGuard {
        const scene::FileStepSnapshot& snap;
        bool& committed;
        bool& retry;
        std::string& err;
        bool armed = true;
        ~FileStepReadGuard() {
            if (!armed || committed) return;
            std::vector<std::string> step_changed;
            std::string step_err;
            bool dead_step = false;
            if (!scene::end_project_read(snap, step_changed, step_err, &dead_step)) {
                err = std::move(step_err);
                retry = !dead_step;
            }
        }
    } file_step_guard{file_step_snap, file_step_committed, retry_for_file_step, error};
    if (!project.open(root, error)) return false;
    // no pack ships a physics material that exists only in memory (manual 35, "Collider migration")
    if (physics::project_needs_material_migration(project)) {
        error = "the project's colliders still carry friction and restitution, which the scene format 4 step turns into physics materials in memory only: run jage physics materials migrate " + root + " (editor: physics.material.migrate) first";
        return false;
    }
    if (!project.stores().is_null()) {
        if (project.stores().type() != Type::Object) { error = "project.json stores must be an object"; return false; }
        for (const auto& [name, settings] : project.stores().as_object()) {
            if ((name != "steam" && name != "epic") || settings.type() != Type::Object) { error = "project.json stores names an unknown storefront or no settings object: " + name; return false; }
            if (!public_store_settings(settings, error, StoreSection::Settings)) return false;
        }
    }
    if (!o.storefront.empty() && (o.storefront != "steam" && o.storefront != "epic")) { error = "--storefront is steam or epic"; return false; }
    if (!o.storefront.empty() && project.stores().find(o.storefront) == nullptr) { error = "project.json stores has no " + o.storefront + " layout"; return false; }
    if (o.storefront.empty() && !project.stores().is_null()) { error = "this project declares stores: build with --storefront steam or epic"; return false; }
    for (const std::string& unknown : project.unknown_keys()) result.warnings.push_back(unknown);
    for (const std::string& unknown : assets::package_unknown_keys(project.folder())) result.warnings.push_back(unknown);
    for (const std::string& link : assets::package_link_lines(project.folder())) result.warnings.push_back(link);
    for (const std::string& line : assets::missing_tools_lines(project.folder())) result.warnings.push_back(line);
    if (o.profile != "desktop" && std::none_of(project.profiles().begin(), project.profiles().end(), [&](const scene::Profile& p) { return p.name == o.profile; })) { error = "project.json has no profile " + o.profile; return false; }
    const Value* profile_settings = nullptr;
    for (const scene::Profile& p : project.profiles()) if (p.name == o.profile) profile_settings = &p.settings;
    {
        splash::SplashSettings splash_check;
        std::vector<std::string> splash_issues;
        (void)splash::settings_from_json(splash::project_splash_json(project.settings(), profile_settings), splash_check, splash_issues);
        for (const std::string& si : splash_issues) result.warnings.push_back(si);
    }
    {
        if (const std::vector<std::string> issues = renderer::quality_issues(project.settings(), profile_settings); !issues.empty()) { error = issues.front(); return false; }
        for (const std::string& note : renderer::quality_notes(project.settings(), profile_settings)) result.warnings.push_back(note);
        result.quality_tier = renderer::resolve_quality_tier(project.settings(), profile_settings, o.profile, result.family).name;
        result.renderer_defaults = renderer::tier_defaults_applied(project.settings(), profile_settings, result.quality_tier);
    }
    // a release client's C# compiles on its own system: said before the packs, the census and any write
    if (!il) {
        const Value* pl = project.settings().find("player");
        const Value* named = pl != nullptr ? pl->find("assemblies") : nullptr;
        if (!o.assemblies.empty() || (named != nullptr && named->type() == Type::Array && !named->as_array().empty()) || scripting::project_has_code(root)) {
            std::string why = native_client_refused(*exporter, host_platform());
            if (why.empty()) why = exporter->csharp_lacks(runtime);
            if (!why.empty()) { error = o.platform == "web" ? why : std::string(detail::article(o.platform)) + " " + o.platform + " client's C# does not compile on " + host_platform() + ": " + why; return false; }
        }
    }
    input.profile_settings = profile_settings;
    const Value* framework_setting = project.settings().find("framework");
    input.framework = !o.server && framework_setting != nullptr && framework_setting->type() == Type::Bool && framework_setting->as_bool();
    job->set_input(input);
    // the platform's settings (an application bundle's, an APK's), read and checked before anything is written
    AppSettings app;
    if (!read_app_settings(project.settings(), project.name(), app, error)) return false;
    if (!o.development) {
        const auto* player = project.settings().find("player");
        if (player && (player->find("annotate_clip_seconds") || player->find("annotate_clip_width")))
            result.warnings.push_back("settings.player.annotate_clip_seconds and annotate_clip_width are ignored without --development");
    }
    if (!detail::parse_max_variants_per_material(project.settings().find("build"), result.max_variants_per_material, error)) return false;
    if (o.release && !app.version_set)
        result.warnings.push_back("settings.player.version is not set: this release build uses the default " + std::string(core::kDefaultProductVersion) +
                                  ", which App Store Connect refuses on a second release with the same short version string");
    {
        StorageSettings storage;
        StoragePolicy runtime_policy;
        if (!read_storage_settings(project.settings(), profile_settings, storage, error)) return false;
        if (!read_runtime_storage_policy(input.runtime_json, o.platform, runtime_policy, error)) return false;
        const platform::WriteBudget host_budget = o.platform == host_platform() ? platform::write_budget() : platform::WriteBudget{};
        const StoragePolicy policy = effective_storage_policy(o.platform, exporter->storage_policy(), runtime_policy, host_budget);
        if (!o.server && !validate_storage_budget(o.platform, storage, policy, error)) return false;
    }
    if (!job->open(project.settings(), app, error)) return false;
    const std::string layout_rel = job->layout_folder();
    const std::string layout = platform::join(out, layout_rel);
    const auto in_out = [&](const std::string& listed) { return layout_rel.empty() ? listed : platform::normalize(layout_rel + "/" + listed); };

    // Hold the project's derived data against eviction and clearing from before the build state is read to the end.
    const std::uint64_t cache_max_bytes = assets::derivation_cache_max_bytes_for_project(root);
    assets::DerivationCache build_cache_guard(platform::join(root, "cache/derived"), assets::CacheServerClient{}, cache_max_bytes);
    assets::DerivationCache::PinScope build_cache_hold(build_cache_guard, true, true);
    assets::DerivationCache::UseSession build_cache_use(build_cache_guard, "build|" + o.platform + (o.server ? "|server|" : o.coreclr ? "|coreclr|" : "||") + o.profile, false);
    // an earlier build in --out: a manifest at its top, or a bundle that is this project's by its manifest or by the project's build state
    const std::string state_file = platform::join(root, "cache/build/state-" + o.platform + (o.server ? "-server" : o.coreclr ? "-coreclr" : "") + ".json");
    std::string recorded_out, ignored_state;
    if (Value recorded; read_json(state_file, recorded, ignored_state)) recorded_out = platform::normalize(BuildState::recorded_out(recorded, root));
    if (!project.give_id(error)) { error = "the project gets no id, which its build folder's marker names: " + error; return false; }
    const OutIdentity out_id{std::string(project.name()), o.platform, std::string(project.id())};
    std::string earlier = find_earlier(out, layout, job->earlier_in_layout(), out_id, recorded_out);
    // any other folder with files in it is not this build's to empty; an existing one is locked for the build at once
    platform::FileLock out_lock;
    if (platform::is_directory(out)) {
        std::map<std::string, std::string> extras;
        if (!extras_sources(project, root, extras, error) || !out_is_own(out, out_id, earlier, recorded_out, *job, extras, error) || !lock_out(out_lock, out, error)) return false;
    }
    if (own_key) {
        ReleaseKey own;
        const platform::WipeOnExit wipe_own(own.key.seed.data(), own.key.seed.size());
        if (!project_release_key(project, own, error)) return false;
        signing.seed = own.key.seed;
        release = true;
        result.release_key_file = own.file;
        if (!own.made) result.report_lines.push_back("  signed with this project's release key, key file " + own.file + " (keep a copy of it)");
        else
            result.notes.push_back("this project has its own release key now, in the file " + own.file + ": keep a copy of that file in a safe place, because a game you have given out takes updates from no other key");
    } else if (release && baked_key.empty() && !project.release_key().empty() && project.release_key() != signing.public_hex()) {
        error = "project.json names the release key " + std::string(project.release_key()) + ", and the key given to this build is " + signing.public_hex() + ": games already given out would refuse it; give the right key, or remove \"release_key\" from project.json";
        return false;
    }
    const std::int64_t started = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::int64_t volume_clock = 0;
    const bool has_volume_clock = assets::volume_clock_ns(platform::join(root, "cache/build"), volume_clock);
    BuildState state(state_file, layout, root, has_volume_clock, volume_clock);
    // a release build reads and writes everything: it never trusts file stamps
    state.load(o.clean || o.release || !platform::exists(platform::join(layout, "manifest.json")));

    std::set<std::array<std::uint8_t, 32>> packed_derived;
    const auto note_packed_derived = [&](std::string_view rel) {
        core::Sha256 key;
        if (parse_derived_path_key(rel, key)) packed_derived.insert(key.bytes);
    };

    if (!documents_whole(project, o.development, error)) return false;
    std::vector<OutFile> baked_files;
    if (const auto* settings = project.settings().find("build"); settings && settings->find("bake_steps")) {
        StageClock bake_clock(&result, &o.stage_ended);
        if (!detail::bake_steps(project, o, baked_files, result.notes, error)) return false;
        if (!baked_files.empty()) bake_clock.end("bake");
    }
    Collected c;
    const std::string_view effective_family = (o.platform == "ios" || o.platform == "android") ? std::string_view("mobile") : std::string_view(result.family);
    // a mobile client outside iOS ships a texture pack per format (manual 28, "Texture packs"); every iOS device samples ASTC
    c.texture_format_packs = effective_family == "mobile" && o.platform != "ios";
    const std::string_view tex_profile = renderer::bind_texture_profile(o.profile, effective_family);
    if (!collect(root, c, result.warnings, error, &result, o.server, tex_profile, o.profile, effective_family, &o.stage_ended, o.development, o.textures_by_path, o.assemblies, o.modules)) return false;
    if (const std::string targets = o.server || result.shaped_lamp_documents.empty() ? std::string() : plain_lamp_targets(*exporter, project.settings()); !targets.empty())
        result.warnings.push_back(renderer::plain_lamps_text(result.shaped_lamp_documents, targets));
    if (!c.excluded_assets.empty()) {
        Array ex_arr;
        std::string ex_line;
        for (const std::string& ep : c.excluded_assets) {
            ex_arr.emplace_back(ep);
            ex_line += (ex_line.empty() ? "" : ", ") + ep;
        }
        result.report.emplace_back("excluded_assets", Value(std::move(ex_arr)));
        const bool others = c.excluded_tool_files || std::ranges::any_of(c.excluded_assets, [](const auto& path) { return path.ends_with(".shadergraph.json"); });
        result.report_lines.push_back((others ? "  excluded assets (" : "  excluded development assets (") + std::to_string(c.excluded_assets.size()) + "): " + ex_line);
    }
    run_after_collect_hook();
    if (!o.server) {
        std::vector<std::string> mat_paths;
        for (const PackItem& item : c.items) {
            if (!item.key.starts_with("asset:")) continue;
            const std::string_view rel = std::string_view(item.key).substr(6);
            if (rel.ends_with(".material.json")) mat_paths.emplace_back(rel);
        }
        MaterialVariantReport variant_report;
        const bool within_limit = detail::account_material_variants(root, project.settings().find("build"), mat_paths, variant_report, error, true);
        result.max_variants_per_material = variant_report.max_variants_per_material;
        result.total_material_variants = variant_report.total_variants;
        result.material_variants = std::move(variant_report.materials);
        result.warnings.insert(result.warnings.end(), variant_report.warnings.begin(), variant_report.warnings.end());
        if (!within_limit) return false;
    }
    StageClock clock(&result, &o.stage_ended);
    // streamed worlds: every index validated, a server build's chunk packages baked (manual 41)
    std::vector<WorldShip> worlds;
    if (!bake_worlds(root, project, o, state, c.items, worlds, c.derived.carried, &result, error)) return false;
    if (!o.server) {
        for (const WorldShip& w : worlds)
            for (const std::string& blob : w.terrain_layer_blobs) {
                for (const std::string& src : w.terrain_layer_sources) c.note_derivation(blob, "terrain_layers", "assets/" + src);
                if (w.terrain_layer_sources.empty()) c.note_derivation(blob, "terrain_layers", "worlds/" + w.name);
            }
        std::set<std::string> strip_terrain_layers;
        for (const WorldShip& w : worlds)
            for (const std::string& src : w.terrain_layer_sources)
                if (!c.keep_texture_source.contains(src)) strip_terrain_layers.insert(src);
        if (!strip_terrain_layers.empty()) {
            for (PackItem& item : c.items) {
                if (!item.key.starts_with("asset:")) continue;
                const std::string apath = item.key.substr(6);
                if (!strip_terrain_layers.contains(apath)) continue;
                const std::string src_entry = "assets/" + apath;
                bool erased = false;
                for (std::size_t k = 0; k < item.files.size();) {
                    if (item.files[k] == src_entry) {
                        item.files.erase(item.files.begin() + static_cast<std::ptrdiff_t>(k));
                        item.sources.erase(item.sources.begin() + static_cast<std::ptrdiff_t>(k));
                        erased = true;
                    } else {
                        ++k;
                    }
                }
                if (erased) ++result.textures_stripped;
            }
        }
    }
    if (!derive_scene_files(root, project, o, c.items, error)) return false;
    if (!worlds.empty()) clock.end("streaming");
    PacksDocument packs;
    std::vector<std::string> issues;
    if (!load_packs(root, c.items, packs, issues)) { error = "packs.json: " + issues.front(); return false; }
    // a far-field bake that names no sources may carry any file: refused beside an encrypted pack, built with a note in a clear layout
    {
        const auto sealed = std::find_if(packs.packs.begin(), packs.packs.end(), [](const PackDecl& d) { return d.encrypted; });
        std::size_t unsourced = 0;
        std::string rebakes;
        for (const WorldShip& w : worlds) {
            if (w.unsourced_proxies.empty()) continue;
            const std::string rebake = "run jage hlod bake " + std::string(project.folder()) + " " + w.name;
            if (sealed != packs.packs.end()) {
                error = "world " + w.name + ": chunk " + w.unsourced_proxies.front() + ": its far-field bake names no sources and the layout has the encrypted pack " + sealed->name + ": " + rebake;
                return false;
            }
            unsourced += w.unsourced_proxies.size();
            rebakes += (rebakes.empty() ? "" : "; ") + rebake;
        }
        if (unsourced > 0)
            core::emit(core::Severity::Info, "build", "the far-field bakes of " + std::to_string(unsourced) + " chunks name no sources, which a layout without an encrypted pack does not need: " + rebakes + " to record them");
    }
    Assignment a = assign_packs(packs, c.items, o.platform, o.development);
    check_derived_packs(packs, c.items, c.derived, o.platform, a, o.development);
    if (!a.issues.empty()) {
        error = "the pack layout does not validate on " + o.platform + ":";
        for (const std::string& i : a.issues) error += "\n  " + i;
        return false;
    }
    std::map<std::string, std::vector<std::uint8_t>> deflated;  // a chunk package's deflated bytes by hash, made once for the index
    Array world_list;
    if (!finish_worlds(root, packs, a, c.items, worlds, deflated, world_list, error)) return false;
    result.layout_hash = a.layout_hash;
    const PlatformPacking& pp = packs.platform(o.platform);

    std::vector<OutFile> files;
    Array content, pack_list;
    std::vector<std::vector<PackEntry>> pack_entries;  // by the pack's place in pack_list, each sorted by hash
    std::set<std::string> start_files;  // what a start reads, as the content list names it
    for (const PackItem& item : c.items) if (item.type == "project" || c.start_items.contains(item.key)) start_files.insert(item.files.begin(), item.files.end());
    for (const Collected::TexturePackFiles& tp : c.texture_packs)
        for (const Collected::TexturePackFile& f : tp.files) if (c.start_items.contains(f.owner)) start_files.insert(f.path);
    for (const Collected::SpriteBlob& blob : c.sprite_blobs) if (c.start_items.contains(blob.owner)) start_files.insert(blob.path);
    for (const auto& item : c.items) {
        if (item.type == "project") {
            c.uses.items[item.key].users.insert(c.uses.ids.at("common"));
            c.uses.items[item.key].order = 0;
        }
        for (const auto& file : item.files) c.uses.file(file, item.key);
    }
    for (const auto& [file, meta] : c.derivations)
        for (const auto& source : meta.inputs) if (source.starts_with("assets/")) c.uses.file(file, "asset:" + source.substr(7));
    for (const auto& tp : c.texture_packs) for (const auto& f : tp.files) c.uses.file(f.path, f.owner);
    for (const auto& blob : c.sprite_blobs) c.uses.file(blob.path, blob.owner);
    for (const auto& path : start_files) c.uses.files[path].start = true;
    std::map<std::string, std::uint64_t> content_size;
    struct Package { std::string path, source; std::vector<std::uint8_t> bytes, deflated; core::Sha256 hash; std::uint64_t size = 0; Compression compression; };
    // writes one pack declaration's packages as its parts, or keeps the parts of the previous build that hold the same input
    const auto write_packs = [&](const PackDecl& d, const PackKey* key, std::vector<Package>& packages) -> bool {
        std::sort(packages.begin(), packages.end(), [](const Package& x, const Package& y) { return x.path < y.path; });
        const std::uint64_t max_size = d.max_size == 0 ? pp.limit : d.max_size;
        std::vector<std::pair<core::Sha256, Compression>> by_content;
        for (const Package& pk : packages) by_content.emplace_back(pk.hash, pk.compression);
        std::vector<detail::BlockSource> sources;
        for (const Package& pk : packages) sources.push_back({pk.path, pk.hash.hex(), 0, c.uses.files[pk.path]});
        const auto saved_order = detail::previous_order(block_base, d.name);
        std::string head_key;
        for (const auto& pk : packages) {
            if (const auto it = c.heads.files.find(pk.path); it != c.heads.files.end()) head_key += pk.path + core::sha256(it->second).hex();
            if (const auto it = c.derivations.find(pk.path); !o.server && it != c.derivations.end() &&
                (it->second.deriver == "texture" || it->second.deriver == "model_texture")) head_key += pk.path;
        }
        const std::string input = pack_input(d.name, pp.chunk, pp.align, pp.align_from, max_size, key, by_content) + detail::order_key(sources, saved_order) + (head_key.empty() ? "" : "heads2:" + core::sha256(head_key).hex());
        // the same packages, chunk, split and key as a pack of the previous build still in the folder: its parts stay
        if (std::vector<std::string> kept; state.pack_parts(input, kept)) {
            std::vector<Pack> parts(kept.size());
            bool ok = true;
            for (std::size_t i = 0; i < kept.size() && ok; ++i) ok = parts[i].open(platform::join(layout, kept[i]), error);
            std::vector<int> part_of(packages.size(), -1);
            for (std::size_t k = 0; k < packages.size() && ok; ++k) {
                for (std::size_t i = 0; i < parts.size() && part_of[k] < 0; ++i) if (parts[i].find(packages[k].hash) != nullptr) part_of[k] = static_cast<int>(i);
                ok = part_of[k] >= 0;
            }
            if (ok) {
                const std::int64_t base = static_cast<std::int64_t>(pack_list.size());
                for (std::size_t i = 0; i < kept.size(); ++i) {
                    BuildState::Stamp stamp;
                    (void)state.output_unchanged(kept[i], stamp);
                    PackReport rep;
                    rep.name = d.name;
                    rep.file = kept[i];
                    rep.size = parts[i].size();
                    rep.packages = parts[i].entries().size();
                    std::uint64_t stored = 0;
                    for (const PackEntry& e : parts[i].entries()) { rep.plain += e.size; stored += e.stored; }
                    c.heads.count(parts[i], stored);
                    rep.padding = parts[i].table_offset() - stored;
                    rep.encrypted = d.encrypted;
                    rep.mod_visible = d.mod_visible;
                    rep.reused = true;
                    Object kept_entry{{"name", Value(d.name)}, {"file", Value(kept[i])}, {"size", Value(rep.size)}, {"table", Value(parts[i].table_hash().hex())},
                                      {"packages", Value(rep.packages)}, {"encrypted", Value(d.encrypted)}, {"mod_visible", Value(d.mod_visible)}};
                    if (!d.texture_format.empty()) kept_entry.emplace_back("texture_format", Value(d.texture_format));
                    pack_list.emplace_back(std::move(kept_entry));
                    pack_entries.emplace_back(parts[i].entries().begin(), parts[i].entries().end());
                    result.packs.push_back(rep);
                    OutFile f{kept[i], "content", {}, {}, false, true, stamp.hash, stamp.size};
                    files.push_back(std::move(f));
                    state.pack(input, kept[i]);
                }
                for (std::size_t k = 0; k < packages.size(); ++k)
                    content.emplace_back(Object{{"path", Value(packages[k].path)}, {"hash", Value(packages[k].hash.hex())}, {"size", Value(packages[k].size)}, {"pack", Value(base + part_of[k])}});
                return true;
            }
            error.clear();
        }
        for (Package& pk : packages) {
            if (pk.bytes.size() != pk.size) {
                if (!platform::read_file(pk.source, pk.bytes)) return cannot_read(pk.source, error);
                pk.hash = core::sha256(pk.bytes);
                pk.size = pk.bytes.size();
            }
            if (!il && is_managed_assembly(pk.bytes)) { error = "a client build ships no IL, and " + pk.source + " is a .NET assembly"; return false; }
            if (pk.compression == Compression::Deflate) {
                if (const auto z = deflated.empty() ? deflated.end() : deflated.find(pk.hash.hex()); z != deflated.end()) pk.deflated = std::move(z->second);
                else pk.deflated = assets::zlib_deflate(pk.bytes);
            }
        }
        for (std::size_t i = 0; i < packages.size(); ++i) {
            const auto& pk = packages[i];
            if (const auto it = c.derivations.find(pk.path); !o.server && it != c.derivations.end() &&
                (it->second.deriver == "texture" || it->second.deriver == "model_texture")) {
                assets::TextureBlob chain;
                if (assets::deserialize_texture(pk.bytes, chain)) {
                    auto tail = assets::texture_head(chain);
                    if (!tail.empty()) c.heads.files.emplace(pk.path, std::move(tail));
                }
            }
            if (const auto it = c.heads.files.find(pk.path); it != c.heads.files.end()) sources[i].head = it->second.size() + (key ? 16 : 0);
            sources[i].hash = pk.hash.hex();
            sources[i].stored = (pk.compression == Compression::Deflate ? pk.deflated.size() : pk.bytes.size()) + (key ? 16 : 0);
        }
        const detail::BlockLayout rule{pp.chunk, pp.align == 0 ? pp.chunk : pp.align, pp.align_from, max_size};
        std::map<std::string, detail::Users> users;
        std::map<std::string, std::vector<std::uint8_t>*> by_hash;
        for (const auto& src : sources) {
            users[src.hash].merge(src.need.users);
            if (!src.head) continue;
            auto& data = c.heads.files.at(src.path);
            auto& other = by_hash[src.hash];
            if (!other) { other = &data; continue; }
            if (*other == data) continue;
            assets::ModelHead a, b;
            if (assets::read_head(*other, a) && assets::read_head(data, b)) {
                a.merge(b);
                *other = assets::write_head(a);
            }
        }
        for (auto& src : sources) if (auto h = by_hash.find(src.hash); h != by_hash.end())
            src.head = h->second->size() + (key ? 16 : 0);
        const auto order = detail::place_blocks(std::move(sources), saved_order, rule);
        std::map<std::array<std::uint8_t, 32>, std::int64_t> written;
        for (std::size_t first = 0; first < order.size();) {
            const auto part = order[first].part;
            std::vector<PackageInput> inputs;
            std::size_t end = first + 1;
            while (end < order.size() && order[end].part == part) ++end;
            detail::PartHeads heads(std::span<const detail::Placement>(order).subspan(first, end - first));
            while (first < end) {
                const auto& place = order[first++];
                const auto& pk = packages[place.source];
                inputs.push_back({pk.hash, pk.bytes, pk.compression, pk.compression == Compression::Deflate ? &pk.deflated : nullptr, place.block, place.offset});
                if (auto h = by_hash.find(pk.hash.hex()); h != by_hash.end()) heads.add(inputs.back(), *h->second, users.at(h->first));
            }
            heads.place(rule, key != nullptr);
            std::vector<PackEntry> entries;
            std::vector<std::uint8_t> bytes = write_pack(inputs, pp.chunk, key, entries, pp.align_from, pp.align);
            const std::string file = "packs/" + d.name + (part == 1 ? std::string() : "-" + std::to_string(part)) + ".jagepack";
            Pack check;
            if (!check.open_bytes(bytes, error)) { error = file + ": " + error; return false; }
            PackReport rep;
            rep.name = d.name;
            rep.file = file;
            rep.size = bytes.size();
            rep.packages = entries.size();
            for (const PackEntry& e : entries) rep.plain += e.size;
            std::uint64_t stored = 0;
            for (const PackEntry& e : entries) stored += e.stored;
            c.heads.count(check, stored);
            rep.padding = check.table_offset() - stored;
            rep.encrypted = d.encrypted;
            rep.mod_visible = d.mod_visible;
            Object po;
            po.emplace_back("name", Value(d.name));
            po.emplace_back("file", Value(file));
            po.emplace_back("size", Value(rep.size));
            po.emplace_back("table", Value(check.table_hash().hex()));
            po.emplace_back("packages", Value(rep.packages));
            po.emplace_back("encrypted", Value(d.encrypted));
            po.emplace_back("mod_visible", Value(d.mod_visible));
            if (!d.texture_format.empty()) po.emplace_back("texture_format", Value(d.texture_format));
            const std::int64_t pack_index = static_cast<std::int64_t>(pack_list.size());
            pack_list.emplace_back(std::move(po));
            pack_entries.emplace_back(check.entries().begin(), check.entries().end());
            for (const auto& entry : entries) written.emplace(entry.hash.bytes, pack_index);
            result.packs.push_back(rep);
            OutFile f;
            f.path = file;
            f.cls = "content";
            f.bytes = std::move(bytes);
            files.push_back(std::move(f));
            state.pack(input, file);
        }
        for (const auto& pk : packages)
            content.emplace_back(Object{{"path", Value(pk.path)}, {"hash", Value(pk.hash.hex())}, {"size", Value(pk.size)}, {"pack", Value(written.at(pk.hash.bytes))}});
        return true;
    };
    const auto ships_here = [&](const PackDecl& d) { return pack_ships_on(d, o.platform, o.development); };
    // an encrypted pack's key: --pack-key, else its environment variable; false with `error` when neither gives one
    const auto pack_key = [&](const PackDecl& d, PackKey& env_key, const PackKey*& key) {
        key = nullptr;
        if (!d.encrypted) return true;
        if (const auto it = o.pack_keys.find(d.name); it != o.pack_keys.end()) key = &it->second;
        else if (std::string hex; platform::get_env(env_key_name(d.name), hex)) {
            const platform::WipeOnExit wipe_hex(hex);
            if (parse_key(hex, env_key)) key = &env_key;
        }
        if (key == nullptr) { error = "pack " + d.name + " is encrypted: give its key with --pack-key " + d.name + "=env:<variable>|file:<path> or " + env_key_name(d.name); return false; }
        return true;
    };
    const bool omit_shader_sources = precompiled_shaders && !o.server && !o.development;
    std::map<std::string, std::string> omitted_inputs;
    for (std::size_t p = 0; p < packs.packs.size(); ++p) {
        const PackDecl& d = packs.packs[p];
        if (!ships_here(d)) continue;
        const PackKey* key = nullptr;
        PackKey env_key{};
        const platform::WipeOnExit wipe_env_key(env_key.data(), env_key.size());
        if (!pack_key(d, env_key, key)) return false;
        std::vector<Package> packages;
        ProjectBounds bounds(project);
        for (std::size_t i = 0; i < c.items.size(); ++i) {
            if (a.pack_of[i] != static_cast<int>(p)) continue;
            const auto comp = d.compression.find(c.items[i].type);
            for (std::size_t k = 0; k < c.items[i].files.size(); ++k) {
                note_packed_derived(c.items[i].files[k]);
                note_packed_derived(c.items[i].sources[k]);
                Package pk;
                pk.path = c.items[i].files[k];
                const bool renderer_input = c.derived.renderer_shaders.contains(pk.path);
                if (renderer_input) {
                    if (!project.resolved_root()->inside(c.items[i].sources[k], pk.source, error)) return false;
                } else if (!bounds.keeps(c.items[i].sources[k], pk.source)) { error = bounds.error(); return false; }
                if (!state.hash(pk.source, pk.hash, pk.size, &pk.bytes)) return cannot_read(pk.source, error, c.items[i].sources[k]);
                if (omit_shader_sources && renderer_input) {
                    omitted_inputs.emplace(pk.path, pk.hash.hex());
                    if (!pk.path.starts_with("assets/") || !shader_source(pk.path)) continue;
                }
                if (omit_shader_sources && shader_source(pk.path)) {
                    // a file that is no UTF-8 text is no graph's: the generator takes none
                    if (std::string unread; !result.player_draws || !function_info(pk.source, pk.bytes, unread)) continue;
                    pk.source.clear();
                    pk.path += kFunctionInfo;
                    pk.hash = core::sha256(pk.bytes);
                    pk.size = pk.bytes.size();
                }
                pk.compression = comp == d.compression.end() ? Compression::None : comp->second;
                packages.push_back(std::move(pk));
            }
        }
        if (packages.empty()) continue;
        if (!write_packs(d, key, packages)) return false;
    }
    // a mobile client's texture packs, one per format: the blobs of that format's table, each following its owner's pack (manual 28,
    // "Texture packs"): none from a pack that does not ship here, an encrypted pack's in <pack>.textures-<format> under its key
    std::map<std::string, std::size_t, std::less<>> item_index;
    if (!c.texture_packs.empty())
        for (std::size_t i = 0; i < c.items.size(); ++i) item_index.emplace(c.items[i].key, i);
    for (const Collected::TexturePackFiles& tp : c.texture_packs) {
        std::map<std::string, std::pair<const PackDecl*, std::vector<Package>>> groups;
        TexturePackReport report{tp.format, tp.profile, tp.table, tp.pack, 0, 0};
        ProjectBounds bounds(project);
        for (const Collected::TexturePackFile& f : tp.files) {
            const auto at = item_index.find(f.owner);
            const int owner = at != item_index.end() && at->second < a.pack_of.size() ? a.pack_of[at->second] : -1;
            if (owner < 0) { error = "texture blob " + f.path + " of " + (f.owner.empty() ? std::string("no item") : f.owner) + " is in no pack of the layout on " + o.platform; return false; }
            const PackDecl* d = &packs.packs[static_cast<std::size_t>(owner)];
            if (!ships_here(*d)) continue;
            const bool own = d->encrypted;
            auto& group = groups[own ? d->name + ".textures-" + tp.format : tp.pack];
            group.first = own ? d : nullptr;
            note_packed_derived(f.path);
            Package pk;
            pk.path = f.path;
            if (!bounds.keeps(f.path, pk.source)) { error = bounds.error(); return false; }
            if (!state.hash(pk.source, pk.hash, pk.size, &pk.bytes)) return cannot_read(pk.source, error, f.path);
            pk.compression = f.compression;
            ++report.blobs;
            report.bytes += pk.size;
            group.second.push_back(std::move(pk));
        }
        for (auto& [name, group] : groups) {
            PackDecl decl;
            decl.name = name;
            decl.texture_format = tp.format;
            const PackKey* key = nullptr;
            PackKey env_key{};
            const platform::WipeOnExit wipe_env_key(env_key.data(), env_key.size());
            if (group.first != nullptr) {
                if (!pack_key(*group.first, env_key, key)) return false;
                decl.encrypted = true;
                decl.mod_visible = group.first->mod_visible;
            }
            if (!write_packs(decl, key, group.second)) return false;
        }
        result.texture_packs.push_back(std::move(report));
    }
    clock.end("packs");

    // the default faces the project's languages need (manual 28, "Fonts")
    detail::FontChoice font_choice;
    if (!detail::choose_fonts(root, project.settings().find("build"), font_choice, error)) return false;
    result.warnings.insert(result.warnings.end(), font_choice.warnings.begin(), font_choice.warnings.end());
    {
        std::string shipped, left, languages;
        for (const ui::DefaultFace& f : ui::default_faces())
            for (const std::string_view file : {f.file, f.bold_file})
                if (!file.empty()) (std::find(font_choice.faces.begin(), font_choice.faces.end(), file) != font_choice.faces.end() ? shipped : left) += (std::string(", ") + std::string(file));
        for (const std::string& l : font_choice.languages) languages += ", " + l;
        result.notes.push_back("fonts: ships " + shipped.substr(2) + (languages.empty() ? std::string(" for no declared language") : " for the languages " + languages.substr(2)) +
                               (font_choice.typed_text ? std::string(" and text players type") : font_choice.emoji ? std::string(" and emoji") : std::string()) +
                               (left.empty() ? std::string() : "; leaves out " + left.substr(2)));
    }
    // the engine runtime: the player and everything beside it, unchanged; a client build leaves CoreCLR and Jage.Runtime's IL out
    const std::span<const ExportRuntime> active_runtimes = job->runtimes();
    const bool engine_fonts = detail::from_engine(active_runtimes[0].dir, active_runtimes[0].json, "fonts");
    const std::string font_folder = engine_fonts ? ui::engine_font_directory() : platform::join(active_runtimes[0].dir, "fonts");
    for (const std::string& face : font_choice.faces) {
        const std::string_view part = engine_component("share/jage/fonts/" + face);
        if (!engine_fonts || part == kKindEngine || platform::exists(platform::join(font_folder, face))) continue;
        std::string why;
        if (!core::fetch_engine_part(part, why) && !why.empty()) { error = "the project's languages need " + face + ": " + why; return false; }
    }
    std::vector<std::string> census_runtime_files;
    // the runtime's own symbols (the player's PDB) go beside the game's under the build id, never into the build
    std::vector<std::pair<std::string, std::string>> runtime_symbols;
    const bool framework = input.framework;
    const auto ships_xess = [&] {
        if (o.server) return false;
        for (const std::string& tier : renderer::quality_tier_names(project.settings(), profile_settings)) {
            const Value settings = renderer::project_renderer_json(project.settings(), profile_settings, o.profile, result.family, tier);
            const Value* backend = settings.find("upscaler");
            if (backend && backend->type() == Type::String && backend->as_string() == "xess") return true;
        }
        return false;
    };
    std::map<std::string, std::string> omitted_shaders;
    for (std::size_t ri = 0; ri < active_runtimes.size(); ++ri) {
        std::vector<std::pair<std::string, std::string>> runtime_files;
        std::vector<std::string> symbols;
        if (!runtime_sources(active_runtimes[ri], o.platform, RuntimeSide{o.server, framework, il, engine_fonts}, runtime_files, symbols, error)) return false;
        for (std::string& s : symbols) runtime_symbols.emplace_back(active_runtimes[ri].abi, std::move(s));
        for (const auto& [f, source] : runtime_files) {
            census_runtime_files.push_back(source);
            if (f == "runtime.json" || f == "runtime-notices.json" || (!il && (f.starts_with("dotnet/") || f.starts_with("csharp/")))) continue;
            if (f == "libxess.dll" && !ships_xess()) continue;
            if (!detail::ships_runtime_font(font_choice, f)) continue;
            // the exporter places each file: a bundle's code in Contents/MacOS, an APK's libraries in lib/<abi>, files no build of it ships left out
            OutFile file;
            if (!job->runtime_file_for(ri, f, file)) continue;
            file.cls = "runtime";
            file.source = source;
            if (omit_shader_sources && (shader_source(f) || f.starts_with("shader-dependencies/"))) {
                omitted_shaders.emplace(f, source);
                if (!result.player_draws || !f.starts_with("shaders/shadergraph/")) continue;
                if (!function_info(file.source, file.bytes, error)) return false;
                file.source.clear();
                file.path += kFunctionInfo;
            }
            files.push_back(std::move(file));
        }
    }
    // a step of the exporter over the runtime's files (the splash's stages as Metal libraries)
    if (!job->finish_runtime(files, result, error)) return false;
    // from here the copied player trusts this build's key alone: before its bytes are hashed into the manifest and before the platform signs them
    if (release && baked_key.empty() && !give_players_the_key(files, *job, active_runtimes.size(), signing.public_hex(), error)) return false;
    // the game's code: the project's player.assemblies, player.modules and player.libraries, then the command line's
    std::vector<std::string> code_paths;
    Array assemblies, modules;
    std::vector<std::string> asm_files = {}, mod_files = {};
    if (!check_module_names(project.settings(), error)) return false;
    if (const Value* pl = project.settings().find("player")) {
        if (const Value* list = pl->find("assemblies"); list != nullptr && list->type() == Type::Array) for (const Value& x : list->as_array()) asm_files.push_back(platform::join(root, x.as_string()));
        if (const Value* list = pl->find("modules"); list != nullptr && list->type() == Type::Array) for (const Value& x : list->as_array()) mod_files.push_back(platform::join(root, x.as_string()));
    }
    const bool named_assemblies = !asm_files.empty();
    asm_files.insert(asm_files.end(), o.assemblies.begin(), o.assemblies.end());
    mod_files.insert(mod_files.end(), o.modules.begin(), o.modules.end());
    if (!o.development) {
        for (const auto& file : asm_files) {
            platform::MappedFile assembly;
            if (!assembly.open(file)) { error = file + " cannot be read to check its development mark"; return false; }
            const auto bytes = assembly.bytes();
            if (bytes.empty()) continue;
            const std::string_view image(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            // AssemblyMetadata serializes each short UTF-8 string with its byte count.
            if (image.contains("\x19JAGE-DEVELOPMENT-ASSEMBLY\x04true")) {
                error = file + " is a development assembly. Recompile without JAGE_DEVELOPMENT or build with --development";
                return false;
            }
        }
    }
    // no game named: the project's own C#, compiled from its code folder (manual 39)
    std::string own;
    if (asm_files.empty()) {
        const bool desktop = o.platform == "macos" || o.platform == "windows" || o.platform == "linux";
        if (!scripting::project_code_assembly(root, own, error, o.server, desktop ? std::string_view(o.platform) : std::string_view(), o.development)) return false;
        if (!own.empty()) asm_files.push_back(own);
    }
    // the game's code a server compares (manual 28, "player.code"): the compiled assembly's sources hash, a named game's by its closure;
    // named assemblies without a code folder to hash are untrusted with the reason, as the source run says
    std::string code;
    if (!own.empty() || named_assemblies || scripting::project_has_code(root)) {
        std::string why;
        if (!own.empty()) {
            code = scripting::assembly_sources(own);
            why = scripting::assembly_sources_why(own);
        } else if (!scripting::sources_hash(root, code, why)) {
            code.clear();
        }
        if (code.size() != 64) {
            code = "untrusted";
            core::emit(core::Severity::Warning, "build", "this build's game code has no sources hash (" + why + "): a server with a known code refuses its clients");
        }
    }
    // the closure's modules and native libraries of each target key after the project's own (manual 45, "Native code")
    std::vector<std::string> package_keys;
    if (job->multi_runtime()) { for (const ExportRuntime& r : job->runtimes()) package_keys.push_back(r.abi); }
    else if (const std::optional<std::string> k = job->native_library_key(); k && !k->empty()) package_keys.push_back(*k);
    else if (o.platform == host_platform()) package_keys.push_back(host_library_key());
    std::vector<PackageNativeFile> package_native;
    for (const std::string& k : package_keys) {
        std::vector<PackageNativeFile> of_key;
        if (!package_native_files(closure, k, of_key, error, o.server)) return false;
        package_native.insert(package_native.end(), of_key.begin(), of_key.end());
    }
    if (job->multi_runtime() && !check_package_abis(closure, package_keys, error)) return false;
    std::string keys_named;
    for (const std::string& k : package_keys) keys_named += (keys_named.empty() ? "" : ", ") + k;
    for (const assets::GamePackage& p : closure)
        if (has_native_parts(p) && std::ranges::none_of(package_native, [&](const PackageNativeFile& f) { return f.package == p.name; }))
            result.notes.push_back("package " + p.name + " " + p.version + " brings no native library or module for " + (package_keys.empty() ? std::string("this runtime, which names no key") : keys_named));
    // a package's file takes no name the project's modules, its native libraries or the game's library have, case folded for every key
    const std::string game_library(platform::file_name(job->native_game_file()));
    for (const PackageNativeFile& f : package_native) {
        const std::string name(platform::file_name(f.file));
        const std::string what = "package " + f.package + " brings the " + (f.module ? "module " : "native library ") + name;
        for (const std::string& m : mod_files)
            if (same_file_name(platform::file_name(m), name)) { error = what + ", which the project's modules name as well"; return false; }
        std::vector<std::string> own_libraries;
        bool own_named = false;
        if (!native_libraries(project.settings(), root, f.key, own_libraries, own_named, error)) return false;
        for (const std::string& l : own_libraries)
            if (same_file_name(platform::file_name(l), name)) { error = what + ", which player.native_libraries names as well"; return false; }
        if ((!game_library.empty() && same_file_name(game_library, name)) || (job->multi_runtime() && same_file_name(name, android::kGameLibrary))) { error = what + ", which is the name of the game's library the build writes"; return false; }
    }
    const std::size_t package_modules_at = mod_files.size();
    for (const PackageNativeFile& f : package_native)
        if (f.module) mod_files.push_back(f.file);
    const std::size_t package_libraries_at = mod_files.size();
    if (job->multi_runtime())
        for (const PackageNativeFile& f : package_native)
            if (!f.module) mod_files.push_back(f.file);
    std::vector<std::string> listed_modules;
    // a package's file over a file the build already writes (the runtime's player library, its validation layer) is refused naming the package
    const auto package_of = [&](const std::string& f) {
        const auto owner = std::ranges::find(package_native, f, &PackageNativeFile::file);
        return "package " + (owner != package_native.end() ? owner->package : std::string());
    };
    const auto package_place_free = [&](const std::string& f, const std::string& folder) {
        const std::string name(platform::file_name(f));
        const auto owner = std::ranges::find(package_native, f, &PackageNativeFile::file);
        for (const OutFile& x : files)
            if (same_file_name(x.path, folder + "/" + name)) { error = "package " + (owner != package_native.end() ? owner->package : std::string()) + " brings " + name + ", which is the name of a file the build writes itself (" + x.path + ")"; return false; }
        return true;
    };
    for (std::size_t mi = 0; mi < mod_files.size(); ++mi) {
        const std::string& f = mod_files[mi];
        if (mi >= package_libraries_at) {
            // an APK's package library: lib/<abi>/ by its ELF header, listed as code and no module
            std::string lib_folder;
            if (!job->module_folder_for(f, lib_folder, error)) { error = package_of(f) + "'s native library " + std::string(platform::file_name(f)) + ": " + error; return false; }
            if (!package_place_free(f, lib_folder) || !add_code(f, lib_folder, files, code_paths, error)) return false;
            continue;
        }
        std::string mod_folder;
        if (!job->module_folder_for(f, mod_folder, error)) { if (mi >= package_modules_at) error = package_of(f) + ": " + error; return false; }
        if (mi >= package_modules_at && !package_place_free(f, mod_folder)) return false;
        const std::string name(platform::file_name(f));
        if (!add_code(f, mod_folder, files, code_paths, error)) return false;
        const std::string listed_path = mod_folder + "/" + name;
        if (std::vector<std::uint8_t> bytes; is_dll_name(name) && platform::read_file(f, bytes)) warn_vc_runtime("the module " + listed_path, bytes, result.warnings);
        listed_modules.push_back(listed_path);
        modules.emplace_back(listed_path);
    }
    mod_files.resize(package_libraries_at);
    Array native_listed;
    if (o.server && !job->native_library_key())
        for (const PackageNativeFile& f : package_native)
            if (!f.module) {
                std::vector<std::uint8_t> bytes;
                if (!platform::read_file(f.file, bytes) || !check_desktop_library(bytes, platform::file_name(f.file), f.key, error)) {
                    error = "package " + f.package + " server native library: " + error;
                    return false;
                }
                if (!add_code(f.file, "csharp", files, code_paths, error)) return false;
                native_listed.emplace_back("csharp/" + std::string(platform::file_name(f.file)));
            }
    std::size_t census_module_count = mod_files.size();
    if (!job->check_modules(listed_modules, census_module_count, error)) return false;
    // the project's own code the exporter packs beside the modules (an APK's native libraries)
    if (!job->add_code(files, [&](const std::string& file, const std::string& folder) { return add_code(file, folder, files, code_paths, error); }, error)) return false;
    // the project's own native libraries beside a client's player, where a P/Invoke of the game library finds them (manual 28, "Native libraries")
    if (!place_native_libraries(project.settings(), root, o, *job, package_native, package_keys.empty() ? std::string_view() : std::string_view(package_keys.front()), files, code_paths, native_listed, result, error)) return false;
    // the Steam app id is a desktop client's: every other build reads no Steam setting, whatever its value (manual 28, "Steam app id")
    std::uint32_t configured_steam_app_id = 0;
    if (steam_gate_applies(o.platform, o.server)) {
        if (!steam_app_id(project.settings(), configured_steam_app_id, error)) return false;
        if (!o.development && configured_steam_app_id == kSteamSpacewarAppId) {
            error = "player.steam_app_id is 480 (the Spacewar test id), which a release build refuses: configure the project's own Steam app id or build with --development";
            return false;
        }
        if (configured_steam_app_id == 0)
            for (const NativeLibraryReport& l : result.native_libraries)
                if (is_steam_api_library(l.file)) result.notes.emplace_back("the build places " + std::string(platform::file_name(l.file)) + " and the project sets no player.steam_app_id: this client starts without the Steam startup gate");
    } else if (const Value* pl = project.settings().find("player"); pl != nullptr && pl->find("steam_app_id") != nullptr && pl->find("steam_app_id")->type() != Type::Null) {
        if (o.server)
            result.notes.emplace_back("player.steam_app_id is the client's: a server build does not enforce a Steam client app id");
        else
            result.notes.emplace_back("player.steam_app_id is the desktop client's: " + std::string(detail::article(exporter->display_name())) + " " + std::string(exporter->display_name()) + " build does not enforce a Steam client app id");
    }
    // libraries the game assemblies reference: compiled into a client's library, shipped beside a server's assemblies
    std::vector<std::string> lib_files;
    if (const Value* pl = project.settings().find("player"))
        if (const Value* list = pl->find("libraries"); list != nullptr && list->type() == Type::Array) for (const Value& x : list->as_array()) lib_files.push_back(platform::join(root, x.as_string()));
    lib_files.insert(lib_files.end(), o.libraries.begin(), o.libraries.end());
    // no build carries Debug code, whoever compiled it: its symbols lie inside the assembly, so leaving out *.pdb would not take them away
    std::vector<std::string> code_files = lib_files;
    for (const std::string& f : asm_files) {
        code_files.push_back(platform::normalize(f));
        game_dependencies(platform::normalize(f), code_files);
    }
    for (const std::string& f : code_files) {
        platform::MappedFile assembly;
        if (!assembly.open(f) || assembly.bytes().empty()) continue;
        if (std::string_view(reinterpret_cast<const char*>(assembly.bytes().data()), assembly.bytes().size()).contains("\x13JAGE-DEBUG-ASSEMBLY\x04true")) {
            error = f + " is Debug code, and a build packs Release code alone: compile it in Release (jage script build --code release)";
            return false;
        }
        AssemblyImports imports;
        if (read_assembly_imports(assembly.bytes(), imports) && imports.uses_editor) {
            error = f + " uses Jage.Editor, and a build packs no editor code: take it out of player.assemblies and player.libraries, and out of the code of the game that references it";
            return false;
        }
    }
    std::string game;
    bool has_start_gate = false;
    for (const std::string& m : mod_files) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(m, bytes)) continue;
        constexpr std::string_view kGate = JAGE_MODULE_START_GATE_SYMBOL;
        const std::string_view view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (view.find(kGate) != std::string_view::npos) { has_start_gate = true; break; }
    }
    std::vector<std::pair<std::string, std::string>> game_targets;
    std::vector<std::pair<std::string, std::string>> symbol_sources;
    if (il) {
        for (const std::string& f : asm_files) {
            if (!has_start_gate && scripting::assembly_file_has_start_gate(f)) has_start_gate = true;
            if (!add_code(f, "csharp", files, code_paths, error)) return false;
            assemblies.emplace_back("csharp/" + std::string(platform::file_name(f)));
        }
        // and what their .deps.json names beside them
        std::vector<std::string> libs;
        for (const std::string& f : lib_files) libs.push_back(platform::normalize(f));
        for (const std::string& f : asm_files) game_dependencies(platform::normalize(f), libs);
        for (const std::string& f : libs)
            if (std::find(code_paths.begin(), code_paths.end(), "csharp/" + std::string(platform::file_name(f))) == code_paths.end() && !add_code(f, "csharp", files, code_paths, error)) return false;
    } else if (asm_files.empty() && !lib_files.empty()) {
        error = "a client build compiles libraries into the game's library: name the game with --assembly or player.assemblies";
        return false;
    } else if (!asm_files.empty()) {
        // a client ships no IL: the games and Jage.Runtime become one NativeAOT library per target ABI
        if (const std::string why = native_linker_missing(o.platform, root); !why.empty()) { error = why + ". A test build needs no linker: add --development --coreclr"; return false; }
        const std::vector<NativeBuildTarget> targets = job->native_targets();
        if (targets.empty()) { error = "no NativeAOT build target for " + o.platform; return false; }
        clock.end("code");
        bool all_cached = true;
        for (const NativeBuildTarget& nt : targets) {
            NativeGame ng;
            ng.assemblies = asm_files;
            ng.libraries = lib_files;
            ng.runtime = nt.runtime;
            ng.platform = o.platform;
            ng.platform_sdk = job->native_sdk();
            ng.lock_wait_ms = o.native_lock_wait_ms;
            if (!nt.native_libraries.empty()) ng.native_libraries = nt.native_libraries;
            else for (const NativeLibraryReport& l : result.native_libraries) ng.native_libraries.emplace_back(platform::file_name(l.file));
            if (job->multi_runtime())
                for (const PackageNativeFile& f : package_native)
                    if (!f.module && std::ranges::any_of(closure, [&](const assets::GamePackage& p) { return p.name == f.package && std::ranges::any_of(p.native_libraries, [&](const auto& part) { return part.first == nt.abi && std::ranges::find(part.second, f.file) != part.second.end(); }); }))
                        ng.native_libraries.emplace_back(platform::file_name(f.file));
            if (scripting::find_gc_profile(o.profile) != nullptr) ng.gc_profile = o.profile;
            else if (const std::string why = scripting::gc_profile_error(o.profile); !why.empty()) { error = why; return false; }
            NativeGameResult nr;
            if (!compile_native_game(ng, nr, error)) return false;
            if (nr.has_start_gate) has_start_gate = true;
            all_cached = all_cached && nr.cached;
            if (!result.native_key.empty()) result.native_key += ",";
            result.native_key += nt.abi.empty() ? nr.key : nt.abi + ":" + nr.key;
            if (result.native_inputs.empty()) result.native_inputs = nr.key_inputs;
            result.warnings.insert(result.warnings.end(), nr.warnings.begin(), nr.warnings.end());
            OutFile native{nt.game_file, "code", nr.library, {}, false};
            if (!job->add_native_game(native, error) || !job->add_native_pack_files(nt, nr.pack_files, error)) return false;
            files.push_back(std::move(native));
            game_targets.emplace_back(nt.abi, nt.game_file);
            symbol_sources.emplace_back(nt.abi, nr.symbols);
        }
        clock.end("native");
        game = game_targets.front().second;
        result.native_cached = all_cached;
    }
    platform::ScopedTempDir videos("video-encode", false);
    // project.json build.loose: files and folders a game ships beside its executable as they are (licence notices, a data offer)
    if (const Value* b = project.settings().find("build"))
        if (const Value* loose = b->find("loose"); loose != nullptr && loose->type() == Type::Array)
            for (const Value& x : loose->as_array()) {
                std::string rel, why;
                if (!platform::fold_relative(x.as_string(), rel, why) || rel.find(':') != std::string::npos) { error = "build.loose names " + x.as_string() + ", not a path inside the project"; return false; }
                std::string from;
                std::vector<std::string> inside;
                ProjectBounds bounds(project);
                if (!bounds.keeps(rel, from)) { error = "build.loose: " + bounds.error(); return false; }
                if (platform::is_directory(from)) { if (!list_files(from, "", inside, error, &bounds, rel)) return false; }
                else if (platform::exists(from)) inside.emplace_back();
                else { error = "build.loose names " + rel + ", which does not exist"; return false; }
                if (!bounds.error().empty()) { error = "build.loose: " + bounds.error(); return false; }
                for (const std::string& f : inside) {
                    const std::string path = f.empty() ? rel : rel + "/" + f;
                    if (!baked_files.empty()) {
                        std::string first = path.substr(0, path.find('/'));
                        for (char& ch : first) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                        if (first == "baked") { error = "build.loose: " + path + " uses the baked folder reserved for bake steps"; return false; }
                    }
                    if (omit_shader_sources && (shader_source(path) || c.derived.renderer_shaders.contains(path))) {
                        error = "build.loose would ship shader source " + path + " in a client: remove it from the loose data or use --development";
                        return false;
                    }
                    auto source = f.empty() ? from : platform::join(from, f);
                    if (!o.server && !jage::build::encode_movie(o.platform, source, videos, files.size(), error)) return false;
                    files.push_back(OutFile{path, "data", std::move(source), {}, false});
                }
            }

    for (auto& baked_file : baked_files) {
        if (omit_shader_sources && shader_source(baked_file.path)) { error = "a bake step would ship shader source " + baked_file.path; return false; }
        if (is_managed_assembly(baked_file.bytes)) { error = "a bake step cannot ship a managed assembly: " + baked_file.path; return false; }
        files.push_back(std::move(baked_file));
    }

    // a loose .NET assembly is refused before the census plays
    const auto ships_il = [&](std::span<const std::uint8_t> bytes, const std::string& path) {
        if (il || !is_managed_assembly(bytes)) return false;
        error = "a client build ships no IL, and " + path + " is a .NET assembly: name game code with --assembly, it ships compiled";
        return true;
    };
    for (const OutFile& f : files)
        if (platform::MappedFile loose; f.cls == "data" && !f.source.empty() && loose.open(f.source) && ships_il(loose.bytes(), f.path)) return false;

    // no client carries code of the server alone, whichever of its files holds it (manual 28, "Server code never ships in a client")
    if (!o.server || !o.development)
        for (const OutFile& f : files) {
            platform::MappedFile held;
            std::span<const std::uint8_t> bytes = f.bytes;
            if (bytes.empty() && f.cls != "content" && !f.source.empty()) {
                if (!held.open(f.source)) return cannot_read(f.source, error);
                bytes = held.bytes();
            }
            std::vector<std::string> names;
            if (f.cls == "content" || !is_native_image(bytes)) continue;
            if (!o.development) {
                constexpr std::string_view mark = "JAGE-DEVELOPMENT-MODULE:";
                const std::string_view image(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                for (auto at = image.find(mark); at != image.npos; at = image.find(mark, at + mark.size())) {
                    const auto tail = image.substr(at + mark.size());
                    const auto end = tail.find_first_of(";\0", 0, 2);
                    if (end == tail.npos || tail[end] != ';') continue;
                    error = f.path + " contains development module " + std::string(tail.substr(0, end)) +
                            ". Recompile the module without DEVELOPMENT or build with --development";
                    return false;
                }
            }
            if (!o.server) server_only_marks(bytes, names);
            if (names.empty()) continue;
            error = "a client build holds no server code, and " + f.path + " holds " + (names.size() == 1 ? std::string("the server-only library ") : std::string("the server-only libraries "));
            for (std::size_t i = 0; i < names.size(); ++i) error += (i != 0 ? ", " : "") + names[i];
            error += ": SERVER_LIBRARIES of jage_module() go into the server's player alone";
            return false;
        }

    // a client's shaders: what its census asks for, compiled here into a pack the player reads instead of compiling (manual 28, "Precompiled shaders")
    std::vector<detail::CensusRun> census_runs;
    std::vector<assets::GlyphUse> census_glyphs;  // what the census runs' UI drew (manual 28, "Glyph pages")
    // the census's packs: one, or for an Android client one per graphics API its player.android_graphics_classes lists (manual 28, "Android")
    struct CensusPass {
        std::string name, pack, census_stage, shaders_stage;
        std::vector<detail::CensusForm> forms;  // the GL pass's forms share its census, its cache and its pack
        rhi::TargetLimits limits = rhi::TargetLimits::None;
        bool main = false;
    };
    std::vector<CensusPass> census_passes;
    detail::ParkedFiles parked(platform::join(root, "cache/build"));
    // the finished packs wait on disk while the census plays: this process gives their memory back
    const auto park_packs = [&]() -> bool {
        for (OutFile& f : files) {
            if (f.kept || f.cls != "content" || !f.source.empty() || f.bytes.size() < (std::size_t{1} << 20)) continue;
            f.hash = core::sha256(f.bytes);
            f.size = f.bytes.size();
            if (!parked.park(f.bytes, f.parked, error)) return false;
        }
        deflated.clear();
        platform::release_free_heap();
        return true;
    };
    {
        rhi::GraphicsPacks graphics_packs;
        const bool android = census_traits.graphics_packs;
        if (android && !rhi::read_graphics_packs(project.settings(), graphics_packs, error)) return false;
        if (!android || graphics_packs.spirv) census_passes.push_back(CensusPass{"", kShaderPack, "census", "shaders", {detail::CensusForm{retarget, "cache/pipelines.list"}}, retarget_limits, false});
        if (census_traits.gles_fallback && census_plan == detail::CensusPlan::Retarget)
            census_passes.push_back(CensusPass{"gles", kShaderPackGles, "census-gles", "shaders-gles", {{shaders::Target::GlslEs, "cache/pipelines-gles.list"}}, rhi::TargetLimits::Gles30, false});
        if (android && graphics_packs.gles && census_plan == detail::CensusPlan::Retarget)
            census_passes.push_back(CensusPass{"gles", kShaderPackGles, "census-gles", "shaders-gles", detail::gles_census_forms(graphics_packs), rhi::TargetLimits::Gles30, false});
        if (!census_passes.empty()) census_passes.front().main = true;
    }
    const Value* build_settings = project.settings().find("build");
    const Value* census_settings = build_settings != nullptr ? build_settings->find("shader_census") : nullptr;
    std::vector<std::vector<std::string>> census_keywords;
    std::vector<std::string> census_flipped;
    if (!o.server && !validate_shader_census_scenes(project, o.development, error)) return false;
    if (census_plan != detail::CensusPlan::None || (!o.server && census_settings != nullptr &&
        (census_settings->find("skip_scenes") != nullptr || census_settings->find("scripted_only") != nullptr))) {
        const auto presets = renderer::quality_tier_names(project.settings(), profile_settings);
        if (!detail::census_runs(census_settings, root, detail::census_other_scenes(project, o.development), presets, census_runs, census_keywords, error, &census_flipped)) return false;
    }
    bool census_ran = false;
    // the graphics pipelines this machine's driver took for the project, or the engine's package brings: the check makes none of them again
    const std::string made_file = platform::join(root, "cache/build/shaders-" + o.platform + "/" + std::string(shaders::kMadePipelinesFile));
    if (census_plan != detail::CensusPlan::None) {
        shaders::MadePipelines pipelines_made;
        if (!detail::parse_max_pipelines_per_tier(build_settings, result.max_pipelines_per_tier, error)) return false;
        for (const CensusPass& pass : census_passes) {
            std::vector<assets::GlyphUse> other_glyphs;
            std::vector<assets::GlyphUse>& pass_glyphs = pass.main ? census_glyphs : other_glyphs;
            // the census's inputs: its runs with their input scripts, the engine that answers them, the runtime the check plays, the content and the code
            core::Sha256Stream census_key;
            // a retargeted census plays within the limits of the exporter's target devices (every Vulkan device's for Android), so any host makes the same list
            const rhi::TargetLimits census_limits = census_plan == detail::CensusPlan::Retarget ? pass.limits : rhi::TargetLimits::None;
            std::string census_runs_text = detail::census_text(census_runs, census_keywords, census_flipped);
            for (std::size_t r = census_runs_text.find(root + "/"); r != std::string::npos; r = census_runs_text.find(root + "/", r + 7)) census_runs_text.replace(r, root.size() + 1, "<root>/");
            census_key.update(census_runs_text + engine + "\n" + o.platform + "\n" + o.profile + "\n" + result.family + "\n" + std::string(rhi::target_limits_name(census_limits)) + "\n" + (pass.name.empty() ? std::string() : pass.name + "\n"));
            std::vector<std::string> census_inputs{platform::executable_path()};
            census_inputs.insert(census_inputs.end(), asm_files.begin(), asm_files.end());
            // a retargeted census plays the game's code built for this machine
            std::vector<std::string> census_mods = census_plan == detail::CensusPlan::Retarget ? std::vector<std::string>{} : mod_files;
            if (census_plan == detail::CensusPlan::Retarget) {
                // --census-module replaces the project's player.census_modules
                census_mods = o.census_modules;
                if (const Value* pl = project.settings().find("player"); census_mods.empty() && pl != nullptr)
                    if (const Value* list = pl->find("census_modules"); list != nullptr && list->type() == Type::Array) for (const Value& x : list->as_array()) census_mods.push_back(platform::join(root, x.as_string()));
                // the closure's modules built for this machine play its census; a package with a module for the target and none for this machine is refused
                std::vector<PackageNativeFile> host_native;
                const std::string host_key = host_library_key();
                if (!package_native_files(closure, host_key, host_native, error)) return false;
                for (const assets::GamePackage& p : closure) {
                    const bool target_module = std::ranges::any_of(p.modules, [&](const auto& part) { return std::ranges::find(package_keys, part.first) != package_keys.end(); });
                    const bool host_module = std::ranges::any_of(p.modules, [&](const auto& part) { return part.first == host_key; });
                    if (target_module && !host_module) {
                        error = "package " + p.name + " " + p.version + " brings a module for " + o.platform + " and none for " + host_key + ", this machine's key: " + std::string(detail::article(o.platform)) + " " + o.platform + " client's shader census plays the game here (manual 45, \"Native code\")";
                        return false;
                    }
                }
                for (const PackageNativeFile& f : host_native)
                    if (f.module && std::ranges::any_of(closure, [&](const assets::GamePackage& p) {
                            return p.name == f.package && std::ranges::any_of(p.modules, [&](const auto& part) { return std::ranges::find(package_keys, part.first) != package_keys.end(); });
                        }))
                        census_mods.push_back(f.file);
                if (census_mods.size() != census_module_count) {
                    error = std::string(detail::article(o.platform)) + " " + o.platform + " client's shader census plays the game on this machine: name each of its " + std::to_string(census_module_count) + " modules built for this machine with --census-module or player.census_modules, " +
                            std::to_string(census_mods.size()) + " named (manual 28, \"Precompiled shaders\")";
                    return false;
                }
            }
            census_inputs.insert(census_inputs.end(), census_mods.begin(), census_mods.end());
            census_inputs.insert(census_inputs.end(), lib_files.begin(), lib_files.end());
            for (const detail::CensusRun& r : census_runs) if (!r.input.empty()) census_inputs.push_back(r.input);
            for (const std::string& f : census_runtime_files) census_inputs.push_back(f);
            for (const std::string& f : census_inputs) {
                core::Sha256 h;
                std::uint64_t size = 0;
                if (!state.hash(f, h, size, nullptr)) return cannot_read(f, error);
                census_key.update(state.key(f) + " " + h.hex() + "\n");
            }
            for (const Value& entry : content) {
                std::string hash = entry.find("hash")->as_string();
                if (entry.find("path")->as_string() == "project.json" && !census_project_hash(c.items, root, hash, error)) return false;
                census_key.update(entry.find("path")->as_string() + " " + hash + "\n");
            }
            for (const auto& [path, hash] : omitted_inputs) census_key.update("shader " + path + " " + hash + "\n");
            // the runs read the project's folder: what they pass over is an input as well
            for (const std::string& f : c.left_out.paths) census_key.update("left-out " + f + "\n");
            for (const WorldShip& w : worlds) {
                census_key.update("world-index " + w.name + " " + core::sha256(w.index).hex() + "\n");
                if (!w.terrain_layers_source.empty()) {
                    core::Sha256 th;
                    std::uint64_t tsize = 0;
                    if (!state.hash(w.terrain_layers_source, th, tsize, nullptr)) return cannot_read(w.terrain_layers_source, error);
                    census_key.update("terrain-layers " + w.name + " " + th.hex() + "\n");
                }
            }
            {
                auto lookup_tsm = [](const Value& obj) -> std::string {
                    const Value* st = obj.find("streaming");
                    if (st == nullptr || st->type() != Type::Object) return {};
                    const Value* cl = st->find("client");
                    if (cl == nullptr || cl->type() != Type::Object) return {};
                    const Value* v = cl->find("terrain_surface_material");
                    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
                };
                std::string surface_mat = profile_settings != nullptr ? lookup_tsm(*profile_settings) : std::string();
                if (surface_mat.empty()) surface_mat = lookup_tsm(project.settings());
                census_key.update("terrain-surface-material " + surface_mat + "\n");
            }
            // build.loose data a census set reads (the world stage's coast): the census plays again when it comes, goes or changes
            for (const OutFile& f : files) {
                if (f.cls == "data" && f.source.empty() && f.path.starts_with("baked/"))
                    census_key.update("data " + f.path + " " + core::sha256(f.bytes).hex() + "\n");
                if ((f.cls != "data" && f.cls != "code") || f.source.empty()) continue;
                core::Sha256 h;
                std::uint64_t size = 0;
                if (!state.hash(f.source, h, size, nullptr)) return cannot_read(f.source, error);
                census_key.update(f.cls + " " + f.path + " " + h.hex() + "\n");
            }
            census_key.update(o.development ? "development\n" : "shipping\n");
            census_key.update(census_plan == detail::CensusPlan::Play ? "play\n" : "retarget\n");
            if (!o.device_table.empty()) census_key.update("device table " + table_text + "\n");
            census_key.update("shader request aliases 1\n");
            const std::string key = census_key.finish().hex();
            // the build's own shader cache: the pack never takes an entry from the user's, which every project and job of the machine writes
            const std::string shader_cache = platform::join(root, "cache/build/shaders-" + o.platform + (pass.name.empty() ? std::string() : "-" + pass.name));
            // every pass's census compiles this machine's target into one folder, so a later pass takes what an earlier one compiled
            const std::string census_cache = platform::join(root, "cache/build/shaders-" + o.platform);
            std::map<std::string, detail::CensusRequest> requests;
            std::vector<detail::ShaderEntry> entries;
            std::vector<std::uint8_t> key_inputs, request_index;
            // the previous build's census holds while its inputs are these and its requests still compile to their keys
            std::string reuse_error;
            std::vector<std::string> reuse_warnings;
            // the census's pipeline list lies beside the build's shader cache under the census key
            const std::string list_file = platform::join(shader_cache, "pipelines-" + key.substr(0, 16) + ".list");
            const std::string tiers_file = platform::join(shader_cache, "pipelines-" + key.substr(0, 16) + ".tiers.json");
            const std::string glyph_file = platform::join(shader_cache, "glyphs-" + key.substr(0, 16) + ".list");
            std::vector<std::uint8_t> pipelines;
            std::vector<TierPipelineCount> tier_pipelines;
            std::string tiers_text;
            auto read_tiers = [&](std::vector<TierPipelineCount>& out) {
                out.clear();
                Value tv;
                core::json::ParseError tpe;
                if (!platform::read_text(tiers_file, tiers_text) || !core::json::parse(tiers_text, tv, tpe) || tv.type() != Type::Array) return false;
                for (const Value& item : tv.as_array()) {
                    if (item.type() != Type::Object) return false;
                    const Value* tn = item.find("tier"), *tp = item.find("pipelines"), *tb = item.find("bytes");
                    if (tn == nullptr || tp == nullptr || tb == nullptr) return false;
                    out.push_back(TierPipelineCount{tn->as_string(), static_cast<std::uint64_t>(tp->as_int()), static_cast<std::uint64_t>(tb->as_int())});
                }
                return true;
            };
            auto write_tiers = [&](const std::vector<TierPipelineCount>& in) {
                Array arr;
                for (const TierPipelineCount& t : in) {
                    arr.emplace_back(Object{{"tier", Value(t.tier)}, {"pipelines", Value(static_cast<std::int64_t>(t.pipelines))}, {"bytes", Value(static_cast<std::int64_t>(t.bytes))}});
                }
                tiers_text = core::json::write(Value(std::move(arr)));
                return platform::write_text(tiers_file, tiers_text);
            };
            const StageLibraries* libraries = job->stage_libraries();
            // a retargeted census: the requests and the list of this machine's census, compiled for each form of the exporter's target
            std::vector<detail::FormOutput> made;
            const auto entries_of = [&](const std::map<std::string, detail::CensusRequest>& asked, std::vector<std::string>& warnings, std::string& why) {
                if (census_plan != detail::CensusPlan::Retarget) {
                    if (!detail::census_entries(asked, root, shader_cache, o.development, entries, warnings, why, libraries, &key_inputs, census_cache, &request_index)) return false;
                    made.assign(1, detail::FormOutput{pipelines, entries.size()});
                    return true;
                }
                if (pass.main) result.shader_target = std::string(shaders::target_name(pass.forms.front().target));
                return detail::form_entries(asked, pipelines, pass.forms, pass.limits, root, shader_cache, o.development, made, entries, warnings, why, libraries, &key_inputs, census_cache, &request_index);
            };
            std::vector<std::uint8_t> glyph_bytes;
            std::string glyph_why;
            const std::string memo_file = platform::join(shader_cache, "census-" + key + ".json");
            const auto lists = [&] { return core::sha256(pipelines).hex() + core::sha256(tiers_text).hex() + core::sha256(glyph_bytes).hex(); };
            std::string source_build;
            const std::string tier_lists = platform::join(root, "cache/build/pipelines-" + o.platform + (pass.name.empty() ? std::string() : "-" + pass.name));
            const auto within_ceiling = [&] { return detail::check_tier_pipeline_ceiling(tier_pipelines, result.max_pipelines_per_tier, error, tier_lists); };
            const bool kept = !o.clean && detail::read_census_pipeline_list(list_file, pipelines) && read_tiers(tier_pipelines) &&
                                platform::read_file(glyph_file, glyph_bytes) && assets::read_glyph_list(glyph_bytes, pass_glyphs, glyph_why) &&
                                BuildState::census(memo_file, key, lists(), requests, source_build);
            // before a shader is compiled for the pack
            if (kept && !within_ceiling()) return false;
            const bool reused = kept && entries_of(requests, reuse_warnings, reuse_error);
            if (reused) {
                result.census_reused += census_runs.size();
                if (std::ranges::find(result.census_builds, source_build) == result.census_builds.end()) result.census_builds.push_back(source_build);
                result.warnings.insert(result.warnings.end(), reuse_warnings.begin(), reuse_warnings.end());
                (void)shaders::read_made_pipelines(made_file, pipelines_made);  // the build's that played it
            } else {
                requests.clear();
                pipelines.clear();
                tier_pipelines.clear();
                pass_glyphs.clear();
                detail::ChildSteps census_steps;
                if (!park_packs()) return false;
                // asked before the players start: each finds every file's answer kept, however many files the scenes are
                if (const jobs::ScopedStart pool; !o.server) (void)renderer::project_uses_stencil(root, &project.settings(), c.left_out);
                const bool census_ok = detail::run_census(root, o.profile, asm_files, census_mods, census_runs, census_cache, requests, pipelines, error, census_limits, result.family, &pass_glyphs,
                                                          &tier_pipelines, &census_steps, c.left_out.paths, &pipelines_made, o.shaders_only, table_text, result.max_pipelines_per_tier, tier_lists);
                result.census_players = census_steps.players;
                if (census_steps.longest_ms >= result.census_longest_step_ms) {
                    result.census_longest_step_ms = census_steps.longest_ms;
                    result.census_longest_step = census_steps.longest;
                }
                if (result.census_sets.empty()) result.census_sets = census_steps.sets;
                if (!census_ok) return false;
                if (!platform::create_directories(shader_cache)) { error = "cannot create " + shader_cache; return false; }
                if (!platform::write_file(list_file, pipelines)) { error = "cannot write " + list_file; return false; }
                if (!write_tiers(tier_pipelines)) { error = "cannot write " + tiers_file; return false; }
                glyph_bytes = assets::write_glyph_list(pass_glyphs);
                if (!platform::write_file(glyph_file, glyph_bytes)) { error = "cannot write " + glyph_file; return false; }
                census_ran = true;
                result.census_runs += census_runs.size();
                if (!within_ceiling()) return false;
            }
            clock.end(pass.main ? "census" : pass.census_stage.c_str());
            if (!reused && !entries_of(requests, result.warnings, error)) return false;
            // what the compiler read, whatever kind of file: none of it may sit in an encrypted pack (manual 28, "Derived blobs and their packs")
            if (!key_inputs.empty()) {
                std::vector<std::string> shader_issues;
                check_shader_inputs(packs, c.items, a, key_inputs, o.platform, shader_issues, o.development);
                if (!shader_issues.empty()) {
                    error = "the shader pack would carry files of an encrypted pack on " + o.platform + ":";
                    for (const std::string& i : shader_issues) error += "\n  " + i;
                    return false;
                }
            }
            // the exporter's step reports and its cache keeps what the last builds used
            if (pass.main && !job->finish_shaders(shader_cache, result, error)) return false;
            state.census_ran(pass.name, key, std::move(requests), reused ? std::string() : memo_file, reused ? std::string() : lists());
            PackDecl shader_pack;
            shader_pack.name = pass.pack;
            std::vector<Package> packages;
            for (detail::ShaderEntry& e : entries) {
                Package pk;
                pk.path = e.path;
                pk.hash = core::sha256(e.bytes);
                pk.size = e.bytes.size();
                pk.bytes = std::move(e.bytes);
                pk.compression = Compression::Deflate;
                packages.push_back(std::move(pk));
            }
            if (pass.main) result.shaders = made.front().entries;
            if (!request_index.empty()) {
                Package pk;
                pk.path = "cache/shaders/" + std::string(pass.pack == kShaderPackGles ? shaders::kGlesRequestIndexFile : shaders::kRequestIndexFile);
                pk.hash = core::sha256(request_index);
                pk.size = request_index.size();
                pk.bytes = std::move(request_index);
                pk.compression = Compression::Deflate;
                packages.push_back(std::move(pk));
            }
            // beside the first pack's entries, what each entry's key was made from (manual 28, "Precompiled shaders"); the reader takes one file
            if (pass.main && !key_inputs.empty()) {
                Package pk;
                pk.path = "cache/shaders/" + std::string(shaders::kKeyInputsFile);
                pk.hash = core::sha256(key_inputs);
                pk.size = key_inputs.size();
                pk.bytes = std::move(key_inputs);
                pk.compression = Compression::Deflate;
                packages.push_back(std::move(pk));
            }
            if (pass.main && !omitted_shaders.empty()) {
                Array list;
                for (const auto& [f, source] : omitted_shaders) {
                    core::Sha256 h;
                    std::uint64_t size = 0;
                    if (!state.hash(source, h, size, nullptr)) return cannot_read(source, error);
                    list.emplace_back(Object{{"path", Value(f)}, {"hash", Value(h.hex())}});
                }
                const std::string text = core::json::write(Value(Object{{"files", Value(std::move(list))}})) + "\n";
                Package pk;
                pk.path = kEngineShaders;
                pk.bytes.assign(text.begin(), text.end());
                pk.hash = core::sha256(pk.bytes);
                pk.size = pk.bytes.size();
                pk.compression = Compression::Deflate;
                packages.push_back(std::move(pk));
            }
            const bool has_entries = !entries.empty();
            for (std::size_t f = 0; f < pass.forms.size(); ++f) {
                std::vector<std::uint8_t>& list = made[f].pipelines;
                const std::uint64_t form_pipelines = rhi::pipeline_list_size(list);
                result.shader_packs.push_back(ShaderPackReport{pass.pack, std::string(shaders::target_name(pass.forms[f].target)), std::string(rhi::target_limits_name(census_limits)), made[f].entries, form_pipelines});
                if (pass.main && f == 0) {
                    result.pipelines = form_pipelines;
                    result.pipeline_list_bytes = list.size();
                    result.tier_pipelines = std::move(tier_pipelines);
                }
                if (!has_entries || form_pipelines == 0) continue;
                Package pk;
                pk.path = pass.forms[f].list_path;
                pk.hash = core::sha256(list);
                pk.size = list.size();
                pk.bytes = std::move(list);
                pk.compression = Compression::Deflate;
                packages.push_back(std::move(pk));
            }
            if (!packages.empty() && !write_packs(shader_pack, nullptr, packages)) return false;
            clock.end(pass.main ? "shaders" : pass.shaders_stage.c_str());
        }
        if (census_ran) {
            shaders::MadePipelines engines{pipelines_made.backend, {}};
            if (const std::string file = detail::engine_made_pipelines(); !file.empty()) (void)shaders::read_made_pipelines(file, engines);
            for (const std::uint64_t hash : pipelines_made.hashes) result.pipelines_from_engine += engines.hashes.contains(hash) ? 1u : 0u;
            if (pipelines_made.hashes.empty()) (void)platform::remove_file(made_file);
            else if (!shaders::write_made_pipelines(made_file, pipelines_made)) { error = "cannot write " + made_file; return false; }
        }
    }
    // the build cache holds the shaders now; the state is not saved, so the next build of the game plays its own census
    if (o.shaders_only) return true;
    // packs a stage splits by its blobs' owners: by pack name, the encrypted pack whose key seals it (none: clear) and its packages
    using OwnedGroups = std::map<std::string, std::pair<const PackDecl*, std::vector<Package>>>;
    const auto write_groups = [&](OwnedGroups& groups) {
        for (auto& [name, group] : groups) {
            PackDecl decl;
            decl.name = name;
            const PackKey* key = nullptr;
            PackKey env_key{};
            const platform::WipeOnExit wipe_env_key(env_key.data(), env_key.size());
            if (group.first != nullptr) {
                if (!pack_key(*group.first, env_key, key)) return false;
                decl.encrypted = true;
            }
            if (!write_packs(decl, key, group.second)) return false;
        }
        return true;
    };
    std::map<std::string, std::size_t, std::less<>> item_at;
    for (std::size_t i = 0; i < c.items.size(); ++i) item_at.emplace(c.items[i].key, i);
    // a client's glyph page sets: after the census, whose runs record the glyphs they drew (manual 28, "Glyph pages")
    if (!o.server) {
        detail::GlyphStageInput gin;
        gin.root = root;
        if (const Value* settings = project.settings().find("ui")) {
            std::vector<std::string> font_issues;
            gin.sdf_size = ui::project_sdf_size(*settings, font_issues);
            if (!font_issues.empty()) { error = font_issues.front(); return false; }
        }
        gin.runtime = active_runtimes[0].dir;
        gin.fonts = font_folder;
        gin.project_fonts = c.fonts;
        gin.default_faces = font_choice.faces;
        gin.subset_sc = font_choice.subset_sc;
        gin.census = census_glyphs;
        std::sort(gin.project_fonts.begin(), gin.project_fonts.end());
        detail::GlyphStageOutput gout;
        if (!detail::glyph_stage(gin, gout, error)) return false;
        result.warnings.insert(result.warnings.end(), gout.warnings.begin(), gout.warnings.end());
        result.notes.insert(result.notes.end(), gout.notes.begin(), gout.notes.end());
        for (auto& [rel, bytes] : gout.shipped_fonts) {
            const std::string want = platform::normalize(platform::join(font_folder, platform::file_name(rel)));
            bool replaced = false;
            for (OutFile& f : files) {
                if (f.cls == "runtime" && !f.source.empty() && platform::normalize(f.source) == want) {
                    f.source.clear();
                    f.bytes = std::move(bytes);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) { error = "shipped font " + rel + " matched no runtime file"; return false; }
        }
        result.glyph_sets = gout.sets.size();
        result.glyph_set_bytes = gout.set_bytes;
        // a set follows its font's pack: a default face's and a clear font's go into jage.glyphs, an encrypted font's into <pack>.glyphs
        struct SetFonts { bool clear = false; std::set<const PackDecl*> sealed; };
        std::map<std::string, SetFonts, std::less<>> set_fonts;
        for (const assets::GlyphTableEntry& e : gout.table.sets) {
            const std::string hex = e.key.hex();
            const std::string gpath = "cache/derived/" + hex.substr(0, 2) + "/" + hex;
            c.note_derivation(gpath, "glyph_pages", e.file);
            SetFonts& sf = set_fonts[gpath];
            if (!e.file.starts_with("assets/")) { sf.clear = true; continue; }
            const auto at = item_at.find("asset:" + e.file.substr(7));
            const int pk = at != item_at.end() && at->second < a.pack_of.size() ? a.pack_of[at->second] : -1;
            if (pk < 0) { error = "the glyph pages of " + e.file + " follow a font that is in no pack of the layout on " + o.platform; return false; }
            const PackDecl& d = packs.packs[static_cast<std::size_t>(pk)];
            if (!ships_here(d)) continue;
            if (d.encrypted) sf.sealed.insert(&d);
            else sf.clear = true;
        }
        // the same font bytes in a clear pack make the set public; two keys have no one pack
        struct SetPack { bool ships = false; const PackDecl* sealed = nullptr; };
        std::map<std::string, SetPack, std::less<>> set_pack;
        for (const auto& [path, sf] : set_fonts) {
            if (!sf.clear && sf.sealed.size() > 1) { error = "the glyph pages " + path + " are those of fonts in two encrypted packs, " + (*sf.sealed.begin())->name + " and " + (*sf.sealed.rbegin())->name + ": put the font into one of them"; return false; }
            set_pack[path] = SetPack{sf.clear || !sf.sealed.empty(), sf.clear || sf.sealed.empty() ? nullptr : *sf.sealed.begin()};
        }
        OwnedGroups glyph_groups;
        std::vector<Package>& packages = glyph_groups[std::string(kGlyphPack)].second;
        const auto add = [](std::vector<Package>& into, std::string path, std::vector<std::uint8_t> bytes) {
            Package pk;
            pk.path = std::move(path);
            pk.hash = core::sha256(bytes);
            pk.size = bytes.size();
            pk.bytes = std::move(bytes);
            pk.compression = Compression::Deflate;
            into.push_back(std::move(pk));
        };
        for (auto& [path, bytes] : gout.sets) {
            const auto sp = set_pack.find(path);
            if (sp == set_pack.end()) { error = "the glyph pages " + path + " are no set of the glyph table"; return false; }
            if (!sp->second.ships) continue;
            note_packed_derived(path);
            if (sp->second.sealed == nullptr) { add(packages, path, std::move(bytes)); continue; }
            auto& group = glyph_groups[sp->second.sealed->name + ".glyphs"];
            group.first = sp->second.sealed;
            add(group.second, path, std::move(bytes));
        }
        const std::string table = assets::glyph_table_json(gout.table);
        add(packages, std::string(assets::kGlyphTablePath), std::vector<std::uint8_t>(table.begin(), table.end()));
        add(packages, std::string(assets::kGlyphListPath), assets::write_glyph_list(gout.list));
        if (!write_groups(glyph_groups)) return false;
        clock.end("glyphs");
    }
    // the sprite stage's blobs, each following its owner's pack (manual 28, "Sprite atlases")
    if (!o.server && !c.sprite_blobs.empty()) {
        OwnedGroups groups;
        for (Collected::SpriteBlob& blob : c.sprite_blobs) {
            const auto at = item_at.find(blob.owner);
            const int owner = at != item_at.end() && at->second < a.pack_of.size() ? a.pack_of[at->second] : -1;
            if (owner < 0) { error = "sprite blob " + blob.path + " of " + blob.owner + " is in no pack of the layout on " + o.platform; return false; }
            const PackDecl* d = &packs.packs[static_cast<std::size_t>(owner)];
            if (!ships_here(*d)) continue;
            const bool sealed = d->encrypted;
            auto& group = groups[sealed ? d->name + ".sprites" : std::string(kSpritePack)];
            group.first = sealed ? d : nullptr;
            note_packed_derived(blob.path);
            Package pk;
            pk.path = std::move(blob.path);
            pk.hash = core::sha256(blob.bytes);
            pk.size = blob.bytes.size();
            pk.bytes = std::move(blob.bytes);
            pk.compression = Compression::Deflate;
            group.second.push_back(std::move(pk));
        }
        c.sprite_blobs.clear();
        if (!write_groups(groups)) return false;
        clock.end("sprites");
    }
    std::sort(content.begin(), content.end(), [](const Value& x, const Value& y) { return x.find("path")->as_string() < y.find("path")->as_string(); });

    if (!job->meta_files(files, error)) return false;
    // layout-extras: files of the project copied into --out as they are, beside the game and outside its manifest
    std::vector<OutFile> extras;
    {
        std::vector<std::string> names;
        ProjectBounds bounds(project);
        if (std::string dir; bounds.keeps("layout-extras", dir) && !list_files(dir, "", names, error, &bounds, "layout-extras")) return false;
        if (!bounds.error().empty()) { error = bounds.error(); return false; }
        for (const std::string& n : names) {
            OutFile extra{n, "extra", platform::join(platform::join(root, "layout-extras"), n), {}, false};
            if (!platform::read_file(extra.source, extra.bytes)) return cannot_read(extra.source, error, "layout-extras/" + n);
            // a script keeps its start: the file is written executable
            extra.executable = extra.bytes.size() > 2 && extra.bytes[0] == '#' && extra.bytes[1] == '!';
            extras.push_back(std::move(extra));
        }
    }
    {
        std::string notices;
        std::vector<std::string> features;
        const auto in_layout = [&](std::string_view path) {
            if (path.ends_with('/')) return std::ranges::any_of(files, [&](const OutFile& f) { return f.cls == "runtime" && f.path.starts_with(path); });
            return std::ranges::any_of(files, [&](const OutFile& f) { return f.path == path; });
        };
        // a server build carries CoreCLR also when the game has no C# of its own
        if (!game.empty() || !assemblies.empty() || in_layout("dotnet/")) features.emplace_back("csharp");
        for (std::string& f : job->notice_features()) features.push_back(std::move(f));
        std::vector<std::string> notice_runtimes;
        notice_runtimes.reserve(active_runtimes.size());
        for (const ExportRuntime& ert : active_runtimes) notice_runtimes.push_back(ert.dir);
        if (!detail::game_notices(notice_runtimes, o.platform, exporter->host_notices(), features, in_layout, notices, error)) return false;
        if (!detail::road_notices(root, notices, error)) return false;
        // Survey data credits from shipped worlds go into THIRD_PARTY_NOTICES.txt and are checked against assets/ui/credits.json.
        result.data_credits.clear();
        for (const scene::DocumentEntry& d : project.documents()) {
            if (d.kind != "world" || !shipped(d, o.development)) continue;
            scene::Document doc;
            std::vector<scene::Issue> doc_issues;
            std::string ignored;
            if (!project.load_document(d.name, doc, doc_issues, ignored)) continue;
            if (doc.kind() == scene::DocumentKind::World && doc.terrain().set && doc.terrain().survey.set && !doc.terrain().survey.credit.empty()) {
                result.data_credits.push_back(DataCredit{d.name, doc.terrain().survey.credit});
            }
        }
        std::sort(result.data_credits.begin(), result.data_credits.end(), [](const DataCredit& a, const DataCredit& b) {
            return a.world < b.world || (a.world == b.world && a.credit < b.credit);
        });
        if (!result.data_credits.empty()) {
            const std::string rule = std::string(80, '=') + "\n";
            if (!notices.empty() && !notices.ends_with('\n')) notices.push_back('\n');
            notices += "\n" + rule + "Data sources\n" + rule + "\n";
            for (const DataCredit& dc : result.data_credits) {
                std::string lf;
                for (std::size_t i = 0; i < dc.credit.size(); ++i)
                    if (dc.credit[i] != '\r') lf += dc.credit[i];
                    else if (i + 1 == dc.credit.size() || dc.credit[i + 1] != '\n') lf += '\n';
                notices += dc.world + ": " + lf + "\n";
            }
            const std::string credits_path = platform::join(root, "assets/ui/credits.json");
            if (!platform::exists(credits_path)) {
                for (const DataCredit& dc : result.data_credits) {
                    result.warnings.push_back("world " + dc.world + " carries survey data credit \"" + dc.credit +
                                              "\", but assets/ui/credits.json is missing: add the credit line there");
                }
            } else {
                std::string credits_text, credits_err;
                ui::CreditsFile credits_file;
                if (!platform::read_text(credits_path, credits_text) || !ui::read_credits(credits_text, credits_file, credits_err)) {
                    result.warnings.push_back("cannot check survey data credits in assets/ui/credits.json: " +
                                              (credits_err.empty() ? std::string("unreadable file") : credits_err));
                } else {
                    std::vector<std::string> lines;
                    lines.push_back(credits_file.title);
                    for (const ui::CreditsSection& sec : credits_file.sections) {
                        lines.push_back(sec.title.text);
                        for (const std::string& n : sec.names) lines.push_back(n);
                        for (const ui::CreditsRole& role : sec.roles) {
                            lines.push_back(role.role.text);
                            for (const std::string& n : role.names) lines.push_back(n);
                        }
                    }
                    for (const DataCredit& dc : result.data_credits) {
                        const bool found = std::any_of(lines.begin(), lines.end(), [&](const std::string& s) {
                            return s.find(dc.credit) != std::string::npos;
                        });
                        if (!found) {
                            result.warnings.push_back("world " + dc.world + " survey data credit \"" + dc.credit +
                                                      "\" is missing from assets/ui/credits.json");
                        }
                    }
                }
            }
        }
        files.push_back(OutFile{"THIRD_PARTY_NOTICES.txt", "meta", {}, std::vector<std::uint8_t>(notices.begin(), notices.end()), false});
    }
    {
        // the closure's own notices, each under the header of THIRD_PARTY_NOTICES.txt, in closure order; no file when no package has any
        const std::string rule = std::string(80, '=') + "\n";
        std::string notices;
        for (const assets::GamePackage& p : closure) {
            if (p.notices.empty()) continue;
            std::string text;
            if (!platform::read_text(p.notices, text)) return cannot_read(p.notices, error, "the notices of package " + p.name + " at " + p.notices);
            // line ends as LF, so a checkout with CRLF writes the same bytes
            std::string lf;
            for (std::size_t i = 0; i < text.size(); ++i)
                if (text[i] != '\r') lf += text[i];
                else if (i + 1 == text.size() || text[i + 1] != '\n') lf += '\n';
            text = std::move(lf);
            notices += (notices.empty() ? "" : "\n") + rule + p.name + " " + p.version + "\nLicence: " + (p.licence.empty() ? "not stated" : p.licence) + "\n" + rule + "\n" + text + (text.ends_with('\n') ? "" : "\n");
        }
        if (!notices.empty()) files.push_back(OutFile{"PACKAGE_NOTICES.txt", "meta", {}, std::vector<std::uint8_t>(notices.begin(), notices.end()), false});
    }
    {
        // player.json only points at the manifest; what the player starts is in the signed manifest
        Object pj;
        pj.emplace_back("manifest", Value("manifest.json"));
        const std::string text = core::json::write(Value(std::move(pj))) + "\n";
        files.push_back(OutFile{"player.json", "meta", {}, std::vector<std::uint8_t>(text.begin(), text.end()), false});
    }
    std::string player_executable, player_path;
    for (const OutFile& file : files)
        if (file.executable) { player_path = file.path; player_executable = std::string(platform::file_name(file.path)); break; }
    const auto first_step_file = files.size();
    if (!run_package_steps(closure, project, o, app.name, player_executable, files, result.package_steps, error, layout, job.get(), &result.notes)) return false;
    for (auto i = first_step_file; i < files.size(); ++i) job->mark_package_binary(files[i]);

    for (OutFile& f : files) {
        if (!f.kept && !f.source.empty()) {
            if (!state.hash(f.source, f.hash, f.size, &f.bytes)) return cannot_read(f.source, error);
            // a stamp hit read nothing: an output the previous build left unchanged with the same hash stays as it is
            BuildState::Stamp prev;
            if (f.bytes.size() != f.size) {
                if (state.output_unchanged(f.path, prev) && prev.hash == f.hash) f.kept = true;
                else if (!platform::read_file(f.source, f.bytes)) return cannot_read(f.source, error);
                else { f.hash = core::sha256(f.bytes); f.size = f.bytes.size(); }
            }
        } else if (!f.kept && f.parked.empty()) {
            f.hash = core::sha256(f.bytes);
            f.size = f.bytes.size();
        }
        if (!f.kept) {
            if (ships_il(f.bytes, f.path)) return false;
            BuildState::Stamp prev;
            f.kept = state.output_unchanged(f.path, prev) && prev.hash == f.hash;
        }
        result.files.push_back(BuildFile{f.path, f.cls, f.hash, f.size, f.code_signed});
        if (f.executable && f.cls == "runtime" && f.path == player_path) result.files.back().program = f.engine_program.value_or(f.hash);
    }
    std::sort(result.files.begin(), result.files.end(), [](const BuildFile& x, const BuildFile& y) { return x.path < y.path; });

    Object identity;
    identity.emplace_back("build", Value(""));
    identity.emplace_back("project", Value(std::string(project.name())));
    identity.emplace_back("product", Value(app.name));
    identity.emplace_back("version", Value(app.version));
    identity.emplace_back("platform", Value(o.platform));
    identity.emplace_back("profile", Value(o.profile));
    identity.emplace_back("storefront", Value(o.storefront));
    identity.emplace_back("engine", Value(engine));
    identity.emplace_back("runtime", Value(list_hash(result.files, "runtime").hex()));
    identity.emplace_back("code", Value(list_hash(result.files, "code").hex()));
    identity.emplace_back("content", Value(list_hash(result.files, "content").hex()));
    identity.emplace_back("layout", Value(a.layout_hash));
    // the configuration this binary's relaxed derivations in the packs were keyed with: a player of another configuration reads them by it
    identity.emplace_back("fp_config", Value(std::string(core::fp_config_id())));
    identity.emplace_back("sequence", Value(o.sequence));
    std::string src_rev = o.source_revision;
    if (src_rev.empty()) (void)platform::get_env("JAGE_BUILD_REVISION", src_rev);
    if (!src_rev.empty()) {
        std::string norm_rev;
        bool rev_ok = src_rev.size() >= 7u && src_rev.size() <= 40u;
        for (const char ch : src_rev) {
            if (ch >= '0' && ch <= '9') norm_rev.push_back(ch);
            else if (ch >= 'a' && ch <= 'f') norm_rev.push_back(ch);
            else if (ch >= 'A' && ch <= 'F') norm_rev.push_back(static_cast<char>(ch - 'A' + 'a'));
            else { rev_ok = false; break; }
        }
        if (!rev_ok) {
            error = "source revision '" + src_rev + "' must be 7 to 40 hexadecimal digits";
            return false;
        }
        identity.emplace_back("source_revision", Value(norm_rev));
    }
    Array file_list;
    for (const BuildFile& f : result.files) {
        Object fo;
        fo.emplace_back("path", Value(f.path));
        fo.emplace_back("class", Value(f.cls));
        fo.emplace_back("size", Value(f.size));
        fo.emplace_back("hash", Value(f.hash.hex()));
        if (f.program) fo.emplace_back("program", Value(f.program->hex()));
        if (f.code_signed) fo.emplace_back("signed", Value(true));
        file_list.emplace_back(std::move(fo));
    }
    Object m;
    m.emplace_back("format", Value("jage-build"));
    m.emplace_back("version", Value(kManifestVersion));
    m.emplace_back("identity", Value(std::move(identity)));
    m.emplace_back("signing", Value(release ? "release" : "development"));
    // signed with the rest: a shipped build's files cannot make it a development build
    if (o.development) {
        m.emplace_back("development", Value(true));
        m.emplace_back("project_commit", Value(revision.commit));
        if (revision.dirty) m.emplace_back("project_dirty", Value(*revision.dirty));
    }
    m.emplace_back("framework", Value(framework));
    m.emplace_back("chunk", Value(pp.chunk));
    m.emplace_back("player", Value(Object{{"project", Value("content")}, {"assemblies", Value(std::move(assemblies))}, {"modules", Value(std::move(modules))}, {"game", Value(game)}, {"game_patch", Value("")}, {"game_hash", Value("")}, {"module_patches", Value(Array{})}, {"code", Value(code)}, {"profile", Value(o.profile)}, {"family", Value(result.family)}}));
    if (!o.storefront.empty()) m.back().second.as_object().emplace_back("store_settings", *project.stores().find(o.storefront));
    if (!game_targets.empty() && !game_targets.front().first.empty()) {
        Object games_obj;
        for (const auto& [abi, gpath] : game_targets) games_obj.emplace_back(abi, Value(gpath));
        m.back().second.as_object().emplace_back("games", Value(std::move(games_obj)));
    }
    if (!native_listed.empty()) m.back().second.as_object().emplace_back("native_libraries", Value(std::move(native_listed)));
    // the closure's packages, which Jage.Packages.Closure() names in the built game (manual 45, "The closure at run time")
    if (!closure.empty()) {
        Array listed;
        for (const assets::GamePackage& p : closure) listed.emplace_back(Object{{"name", Value(p.name)}, {"version", Value(p.version)}, {"prefix", Value(p.prefix)}});
        m.back().second.as_object().emplace_back("packages", Value(std::move(listed)));
    }
    if (configured_steam_app_id != 0) m.back().second.as_object().emplace_back("steam_app_id", Value(static_cast<std::uint64_t>(configured_steam_app_id)));
    // signed with the rest: a client build's files cannot make it a server
    if (o.server) m.back().second.as_object().emplace_back("role", Value("server"));
    if (has_start_gate) m.back().second.as_object().emplace_back("start_gate", Value(true));
    // signed with the rest: a built game reads its fixed scene depth-stencil format from this flag alone
    if (!o.server && renderer::project_uses_stencil(root, &project.settings(), c.left_out)) m.back().second.as_object().emplace_back("stencil", Value(true));
    if (!o.server) {
        scene::Project shipped_project = project;
        c.left_out.take_from(shipped_project);
        assets::Database flipped_db(shipped_project.resolved_root());
        if (flipped_db.open()) flipped_db.ensure_indexed();
        const std::vector<std::string> flipped = renderer::collect_project_flipped_materials(shipped_project, flipped_db, o.profile, &result.warnings);
        if (!flipped.empty()) {
            Array fl;
            for (const std::string& id : flipped) fl.emplace_back(id);
            m.back().second.as_object().emplace_back("flipped_materials", Value(std::move(fl)));
        }
    }
    Array derivation_list;
    if (!c.derivations.empty()) {
        std::map<std::string, std::pair<std::string, std::uint64_t>, std::less<>> shipped_content;
        for (const Value& cv : content) {
            const std::string cp = detail::string_or_empty(cv, "path");
            if (!c.derivations.contains(cp)) continue;
            const Value* sz = cv.find("size");
            shipped_content.emplace(cp, std::make_pair(detail::string_or_empty(cv, "hash"), sz != nullptr && sz->is_number() && sz->as_int() >= 0 ? static_cast<std::uint64_t>(sz->as_int()) : std::uint64_t{0}));
        }
        for (const auto& [cp, hs] : shipped_content) {
            const Collected::DerivedMeta& dm = c.derivations.at(cp);
            Array inps;
            for (const std::string& inp : dm.inputs) inps.emplace_back(inp);
            derivation_list.emplace_back(Object{{"path", Value(cp)}, {"deriver", Value(dm.deriver)}, {"version", Value(static_cast<std::uint64_t>(dm.version))},
                                                {"inputs", Value(std::move(inps))}, {"hash", Value(hs.first)}, {"size", Value(hs.second)}});
        }
    }
    // the engine's shaders and glyphs are read whole at a start; of two shader packs the device picks one, so neither is listed
    std::set<std::int64_t> whole_packs;
    std::vector<StartRead> start_reads;
    for (std::size_t i = 0; i < pack_list.size(); ++i) {
        const std::string name = detail::string_or_empty(pack_list[i], "name");
        if (name == kGlyphPack || (name == kShaderPack && std::ranges::none_of(pack_list, [](const Value& pk) { return detail::string_or_empty(pk, "name") == kShaderPackGles; }))) whole_packs.insert(static_cast<std::int64_t>(i));
    }
    for (const Value& cv : content) {
        const Value* at = cv.find("pack");
        const std::int64_t pack = at != nullptr && at->is_number() ? at->as_int() : -1;
        core::Sha256 hash;
        if (pack < 0 || static_cast<std::size_t>(pack) >= pack_entries.size() || (!whole_packs.contains(pack) && !start_files.contains(detail::string_or_empty(cv, "path"))) ||
            !parse_hex_hash(detail::string_or_empty(cv, "hash"), hash)) continue;
        const std::vector<PackEntry>& entries = pack_entries[static_cast<std::size_t>(pack)];
        const auto e = std::lower_bound(entries.begin(), entries.end(), hash, [](const PackEntry& x, const core::Sha256& h) { return x.hash.bytes < h.bytes; });
        if (e == entries.end() || e->hash != hash) continue;
        const auto i = static_cast<std::size_t>(pack);
        if (e->head_index && i < c.heads.sizes.size()) {
            const auto& head = c.heads.sizes[i].at(hash.hex());
            start_reads.push_back({i, head.offset, head.head});
        }
        start_reads.push_back({i, e->offset, e->stored});
    }
    result.blocks = detail::measure_blocks(c.uses, content, pack_entries, whole_packs);
    c.heads.publish(result.blocks, c.uses, content);
    result.report.emplace_back("blocks", result.blocks.json());
    result.report_lines.push_back("  " + result.blocks.text());
    for (const auto& [name, set] : result.blocks.by_set) {
        const auto percent = set.whole ? 100.0 * static_cast<double>(set.bytes) / static_cast<double>(set.whole) : 0.;
        result.report_lines.push_back("  " + name + " " + std::to_string(set.count) + " head blocks, " +
            std::to_string(set.bytes) + " bytes, " + std::to_string(percent) + "% of body bytes");
    }
    start_reads = detail::join_start_reads(std::move(start_reads));
    std::uint64_t start_bytes = 0;
    for (const StartRead& r : start_reads) start_bytes += r.size;
    result.report.emplace_back("start_reads", Value(Object{{"ranges", Value(static_cast<std::uint64_t>(start_reads.size()))}, {"bytes", Value(start_bytes)}}));
    m.emplace_back("files", Value(std::move(file_list)));
    m.emplace_back("packs", Value(std::move(pack_list)));
    m.emplace_back("start_reads", detail::start_reads_json(start_reads));
    m.emplace_back("content", Value(std::move(content)));
    m.emplace_back("derivations", Value(std::move(derivation_list)));  // empty too: a build without the list is of an engine that recorded none
    m.emplace_back("assets", Value(Array(c.records.begin(), c.records.end())));
    if (!world_list.empty()) m.emplace_back("worlds", Value(std::move(world_list)));
    Value manifest(std::move(m));
    // the build id is the hash of the whole manifest with the id left empty
    result.build_id = core::sha256(core::json::write(manifest)).hex();
    result.signing = release ? "release" : "development";
    if (release) result.release_key = signing.public_hex();
    manifest.find("identity")->set("build", Value(result.build_id));
    const std::string manifest_text = core::json::write(manifest) + "\n";
    const std::span<const std::uint8_t> manifest_bytes(reinterpret_cast<const std::uint8_t*>(manifest_text.data()), manifest_text.size());
    const std::string signature = signing.sign_hex(manifest_bytes) + "\n";
    if (!release) result.warnings.push_back("signed with the development key, which everybody has: build with --release what you give out");

    // the folder becomes this build: changed files written, unchanged ones left in place, files of no build removed and named
    std::set<std::string> listed{in_out("manifest.json"), in_out("manifest.sig")};
    for (const OutFile& f : files) listed.insert(in_out(f.path));
    job->owned(listed);
    for (const OutFile& f : extras) {
        if (listed.contains(f.path) || job->reserved(f.path)) { error = "layout-extras/" + f.path + " is a file the build writes itself"; return false; }
        listed.insert(f.path);
    }
    // the program has the game's name, so a folder of the project may have it too; a file system may take both for one
    const auto folded = [](std::string path) {
        for (char& c : path) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return path;
    };
    const bool taken = std::ranges::any_of(files, [&](const OutFile& f) { return !f.executable && f.path == player_path; });
    if (const std::string program = folded(in_out(player_path)); !player_path.empty())
        for (const std::string& path : listed)
            if (const std::string other = folded(path); other.starts_with(program + "/") || (other == program && (taken || path != in_out(player_path)))) {
                error = "the game's program is " + player_executable + ", and the build holds " + path + " under the same name: rename that one in the project, or give the game another player.product_name";
                return false;
            }
    {
        std::vector<std::string> step_changed;
        std::string step_err;
        bool dead_step = false;
        if (!scene::end_project_read(file_step_snap, step_changed, step_err, &dead_step)) {
            error = std::move(step_err);
            retry_for_file_step = !dead_step;
            file_step_guard.armed = false;
            return false;
        }
        file_step_committed = true;
        file_step_guard.armed = false;
    }
    bool changed = false;
    // the folder becomes this build: locked, held, checked again as it is now, marked, and checked once more before anything goes
    platform::HeldFolder held;
    std::optional<platform::WritesThrough> through;
    {
        std::map<std::string, std::string> extra_sources;
        for (const OutFile& f : extras) extra_sources.emplace(f.path, f.source);
        const bool locked = out_folder_allowed(root, out, error) && lock_out(out_lock, out, error) && held.open(resolved_spelling(out), error);
        // from here every write of this process into --out goes through the held folder, never through a link
        if (locked) {
            through.emplace(held, out);
            earlier = find_earlier(out, layout, job->earlier_in_layout(), out_id, recorded_out);
        }
        if (!locked || !out_is_own(out, out_id, earlier, recorded_out, *job, extra_sources, error) || !write_out_marker(held, out, out_id, error)) return false;
    }
    // the marker read by the path binds to the folder held only while the path leads to it
    const auto replaced = [&](std::string_view refusing) {
        if (held.same(out)) return false;
        error = out_named(out) + " is no longer the folder this build marked: refusing to " + std::string(refusing) + " in it";
        return true;
    };
    if (OutIdentity marked; !read_out_marker(out, marked)) {
        error = out_named(out) + " lost this build's marker while it ran: refusing to remove anything in it";
        return false;
    } else if (!refuse_marked(out, out_id, marked, error) || replaced("remove anything")) {
        return false;
    }
    {
        // what the build before this one wrote, by its manifest, and the packaging around it go without a word; any other file is named
        const std::set<std::string> previous = earlier_files(out, earlier);
        const auto of_earlier = [&](const std::string& f) { return earlier_packaging(earlier, out, f); };
        Value earlier_manifest;
        std::string earlier_unread, unread;
        const Value* earlier_id = !earlier.empty() && read_json(platform::join(earlier, "manifest.json"), earlier_manifest, earlier_unread) ? earlier_manifest.find("identity") : nullptr;
        const std::string earlier_product = earlier_id != nullptr && earlier_id->type() == Type::Object ? detail::string_or_empty(*earlier_id, "product") : std::string();
        std::vector<std::string> present, links;
        if (!list_out_entries(out, "", present, links, unread)) { error = unread_named(out, unread) + ": refusing to remove anything in it"; return false; }
        bool emptied = false;
        // a link goes as itself, never what it points to; one at a listed name makes room for the file
        for (const std::string& l : links) {
            if (job->keep(l)) continue;
            if (std::string why; !held.remove_below(l, why)) { error = "the removal in " + out + " stopped: " + why; return false; }
            emptied = changed = true;
            if (!listed.contains(l)) result.removed.push_back(l);
        }
        for (const std::string& f : present) {
            if (listed.contains(f) || job->keep(f)) continue;
            if (std::string why; !held.remove_below(f, why)) { error = "the removal in " + out + " stopped: " + why; return false; }
            emptied = changed = true;
            if (!previous.contains(f) && !of_earlier(f) && !earlier_package(*job, f, earlier_product)) result.removed.push_back(f);
        }
        std::sort(result.removed.begin(), result.removed.end());
        if (replaced("write anything")) return false;
        if (emptied) remove_empty_folders_below(held, out, "");
        if (!result.removed.empty()) {
            std::string names;
            for (std::size_t i = 0; i < result.removed.size() && i < 5; ++i) names += (i == 0 ? "" : ", ") + result.removed[i];
            result.warnings.push_back("removed " + std::to_string(result.removed.size()) + " file" + (result.removed.size() == 1 ? "" : "s") + " of no build from " + out + ": " + names + (result.removed.size() > 5 ? ", ..." : "") +
                                      "; files to ship beside the game belong in the project's layout-extras folder");
        }
    }
    for (const OutFile& f : files) {
        if (f.kept) { ++result.files_kept; continue; }
        const std::string path = platform::normalize(platform::join(layout, f.path));
        platform::MappedFile lying;
        if (!f.parked.empty() && !lying.open(f.parked)) return cannot_read(f.parked, error);
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, f.parked.empty() ? std::span<const std::uint8_t>(f.bytes) : lying.bytes())) { error = "cannot write " + path; return false; }
        if (f.executable && !platform::set_executable(path)) { error = "cannot mark " + path + " executable"; return false; }
        ++result.files_written;
        changed = true;
    }
    // a file that already holds these bytes stays as it is
    const auto write_changed = [&](const std::string& path, std::span<const std::uint8_t> bytes, bool executable) {
        std::vector<std::uint8_t> there;
        if (platform::read_file(path, there) && there.size() == bytes.size() && std::equal(there.begin(), there.end(), bytes.begin())) return true;
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, bytes) || (executable && !platform::set_executable(path))) { error = "cannot write " + path; return false; }
        changed = true;
        return true;
    };
    const auto bytes_of = [](const std::string& text) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()); };
    for (const OutFile& f : extras) {
        if (!write_changed(platform::join(out, f.path), f.bytes, f.executable)) return false;
        result.extras.push_back(f.path);
    }
    if (!write_changed(platform::join(layout, "manifest.json"), manifest_bytes, false) || !write_changed(platform::join(layout, "manifest.sig"), bytes_of(signature), false)) return false;
    result.layout = layout;
    // the exporter's files around the layout (a bundle's Info.plist) and its executable; else the runtime's player
    if (!job->finish_layout(result, [&](const std::string& path, std::span<const std::uint8_t> bytes, bool executable) { return write_changed(path, bytes, executable); }, error)) return false;
    if (result.executable.empty() && !player_path.empty()) result.executable = platform::join(layout, player_path);
    clock.end("write");
    // a seal (a bundle's signature) follows every change, from the runtime's unsigned files
    const bool rebase = (!game.empty() || !listed_modules.empty()) && !o.code_base.empty();
    // the seal's and the package's tools work in --out by its paths: around them --out is the folder held and no link in it leads out of it
    const auto unlinked = [&](std::string_view refusing) {
        std::vector<std::string> present, links;
        std::string unread;
        if (replaced(refusing)) return false;
        if (!list_out_entries(out, "", present, links, unread)) { error = unread_named(out, unread) + ": refusing to " + std::string(refusing) + " in it"; return false; }
        const std::string own = resolved_spelling(out);
        for (const std::string& l : links) {
            if (holds(own, resolved_spelling(platform::join(out, l)))) continue;
            error = platform::join(out, l) + " turned into a link out of " + out + " while the build ran: refusing to " + std::string(refusing) + " in it";
            return false;
        }
        return true;
    };
    if (!job->prepare_seal(rebase, changed, files, result, error)) return false;
    // with a code base the shipped code stays and the new code becomes a binary diff against it (re-signed: a new build id)
    if (rebase) {
        if (!rebase_game_code(layout, o.code_base, signing, result.build_id, error, true, game.empty() ? nullptr : &game)) return false;
        if (!game.empty()) {
            result.game_library = platform::normalize(platform::join(layout, game));
            if (platform::exists(platform::join(layout, game + ".patch"))) result.game_patch = platform::join(layout, game + ".patch");
        }
        result.module_patches.clear();
        for (const std::string& mod : listed_modules) {
            const std::string mp = platform::join(layout, mod + ".patch");
            if (platform::exists(mp)) result.module_patches.push_back(mp);
        }
        clock.end("code_base");
    }
    const std::size_t stages_before = result.stages.size();
    if (!unlinked("seal the build")) return false;
    if (std::string stage; !job->seal(rebase, release, result, stage, error) || !unlinked("check and package the build")) return false;
    else if (!stage.empty()) clock.end(stage.c_str());
    else if (result.stages.size() != stages_before) {
        clock.restart();
        if (o.stage_ended) for (std::size_t i = stages_before; i < result.stages.size(); ++i) o.stage_ended(result.stages[i].name, result.stages[i].seconds);
    }
    // asked again: the compile lay between the first answer and this write
    if ((!game.empty() || !runtime_symbols.empty()) && !platform::confinement_admits_write(symbols_dir, error)) return false;
    for (const auto& [abi, sym] : runtime_symbols) {
        // one folder per ABI where a build holds several runtimes, as the game's symbols
        const bool per_abi = active_runtimes.size() > 1 && !abi.empty();
        std::string stored;
        if (!store_symbols(sym, per_abi ? platform::join(symbols_dir, result.build_id) : symbols_dir, per_abi ? abi : result.build_id, stored, error)) return false;
        result.runtime_symbols.push_back(std::move(stored));
    }
    if (!game.empty()) {
        result.game_library = platform::normalize(platform::join(layout, game));
        const std::string& dir = symbols_dir;
        if (symbol_sources.size() == 1) {
            if (!store_symbols(symbol_sources[0].second, dir, result.build_id, result.symbols, error)) return false;
        } else {
            for (const auto& [abi, sym] : symbol_sources) {
                std::string stored;
                if (!store_symbols(sym, platform::join(dir, result.build_id), abi, stored, error)) return false;
            }
            result.symbols = platform::join(dir, result.build_id);
        }
    }
    // the default folder keeps the newest builds' symbols; a folder named with --symbols is the caller's store
    if (o.symbols.empty() && (!game.empty() || !runtime_symbols.empty())) {
        std::vector<std::string> pruned, kept_back;
        prune_symbols(symbols_dir, result.build_id, kKeptSymbolBuilds, pruned, kept_back);
        if (!pruned.empty())
            result.notes.push_back("removed the symbols of " + std::to_string(pruned.size()) + " earlier build" + (pruned.size() == 1 ? "" : "s") + " from " + symbols_dir + ", which keeps the newest " + std::to_string(kKeptSymbolBuilds) +
                                   " (--symbols <folder> keeps every build's)");
        for (const std::string& f : kept_back) result.warnings.push_back("cannot remove the symbols of an earlier build, " + f);
    }
    if (!game.empty() || !runtime_symbols.empty()) clock.end("symbols");
    // the check, on the finished and signed build: its player plays the census runs from its own pack, and a request the pack misses fails the build naming it
    if (census_ran && census_plan == detail::CensusPlan::Play) {
        std::vector<std::string> misses;
        detail::ChildSteps check_steps;
        const bool played = detail::check_built(result.executable, census_runs, misses, error, platform::join(out, "shader-check-failed"), &result.shader_check_peak_bytes, &check_steps, {},
                                                platform::exists(made_file) ? platform::absolute_path(made_file) : std::string());
        result.shader_check_players = check_steps.players;
        result.shader_check_longest_step_ms = check_steps.longest_ms;
        result.shader_check_longest_step = check_steps.longest;
        clock.end("shader_check");
        if (played && !misses.empty()) {
            error = "the built game asks for " + std::to_string(misses.size()) + " shader" + (misses.size() == 1 ? "" : "s") + " its shader pack does not hold:";
            for (const std::string& miss : misses) error += "\n  " + miss;
        }
        if (!played || !misses.empty()) {
            // a folder that failed its check does not start: without its signature no player takes the manifest
            (void)platform::remove_file(platform::join(layout, "manifest.sig"));
            error += "\nthe build in " + out + " is left without manifest.sig and does not start";
            return false;
        }
        result.shaders_checked = true;
    }
    // the exporter's package from the written layout (an APK: manifest, theme, icon, the shell, the zip, zipalign, apksigner)
    if (std::string stage; !job->package(result, stage, error) || !unlinked("finish the build")) return false;
    else if (!stage.empty()) clock.end(stage.c_str());
    if (!job->validate_package(project.settings(), app, result, error)) {
        (void)platform::remove_file(platform::join(layout, "manifest.sig"));
        return false;
    }
    // what this build read and left in the folder, for the next build to skip
    std::string ignored;
    if (Value written; read_json(platform::join(layout, "manifest.json"), written, ignored)) state.wrote(written);
    for (const BuildStage& stage : result.stages)
        if (stage.name == "census" || stage.name.starts_with("census-") || stage.name == "shader_check") result.census_minutes += stage.seconds / 60.0;
    if (!state.save(started, result.build_id, result.warnings)) result.warnings.push_back("cannot save the build state into " + root + "/cache/build: the next build reads and writes everything");
    for (const auto& raw : packed_derived) {
        core::Sha256 key;
        key.bytes = raw;
        (void)build_cache_guard.touch(key);
    }
    build_cache_use.started();
    if (const assets::DerivationCache::UseSession::Use use = build_cache_use.finish(); use.over()) result.warnings.push_back("derivation cache: " + assets::DerivationCache::UseSession::over_text(use));
    return true;
}

bool build_in_attempts(const BuildOptions& o, BuildResult& result, std::string& error) {
    constexpr int kMaxFileStepAttempts = 3;
    for (int attempt = 0; attempt < kMaxFileStepAttempts; ++attempt) {
        BuildResult attempt_result;
        std::string attempt_error;
        bool retry = false;
        if (build_project_once(o, attempt_result, attempt_error, retry)) {
            result = std::move(attempt_result);
            return true;
        }
        if (!retry || attempt + 1 == kMaxFileStepAttempts) {
            result = std::move(attempt_result);
            error = std::move(attempt_error);
            return false;
        }
        core::emit(core::Severity::Info, "build", "re-reading " + o.project + ": " + attempt_error);
    }
    return false;
}
}  // namespace

bool build_project(const BuildOptions& o, BuildResult& result, std::string& error) {
    // A long-lived editor may have swept before another build died, and a cache hit starts no player.
    std::string keep_temp;
    if (!platform::get_env("JAGE_KEEP_TEST_TEMP", keep_temp) || keep_temp != "1") platform::sweep_dead_temp_dirs();
    if (!o.device_table.empty() && !o.shaders_only) { error = "--device-table needs --shaders-only: a game is built where a graphics device checks it"; return false; }
    if (!o.shaders_only) return build_in_attempts(o, result, error);
    if (!o.out.empty() || o.release || o.server) { error = "--shaders-only makes no game: no driver checked its pipelines, so it takes neither --out nor --release nor --server"; return false; }
    BuildOptions scratch = o;
    scratch.out = platform::join(platform::normalize(o.project), "cache/build/shaders-only");
    (void)platform::remove_directory(scratch.out);
    const bool ok = build_in_attempts(scratch, result, error);
    (void)platform::remove_directory(scratch.out);
    return ok;
}

namespace {

std::mutex& provider_mutex() { static std::mutex m; return m; }
PackKeyProvider& provider() { static PackKeyProvider p; return p; }

// The same list hash the build wrote into the identity, over the manifest's verified entries of one class.
std::string class_hash(const Value& files, std::string_view cls) {
    std::vector<ClassFile> listed;
    for (const Value& f : files.as_array())
        if (detail::string_or_empty(f, "class") == cls) listed.push_back({detail::string_or_empty(f, "path"), detail::string_or_empty(f, "hash"), detail::string_or_empty(f, "program")});
    return hash_class(listed).hex();
}

// What a built game's check has hashed, shared by the content and its mounted folders.
struct Tally {
    std::uint64_t manifest = 0, pack_files = 0;
    std::atomic<std::uint64_t> code{0}, tables{0}, file_bytes{0}, files{0}, background_bytes{0}, background_chunks{0}, background_files{0};
    std::atomic<bool> background_done{false};
};

// Hash code at start and loose assets on read.
enum class Check : std::uint8_t { Start, Read, Rest };
struct Listed {
    std::string path, cls;
    core::Sha256 hash;
    std::uint64_t size = 0;
    bool code_signed = false;
    Check check = Check::Rest;
};

Check check_of(const std::string& path, const std::string& cls) {
    if (cls == "code" || path.starts_with("csharp/") || path.starts_with("dotnet/")) return Check::Start;
    if (cls == "data" || path.starts_with("shaders/") || path.starts_with("shader-dependencies/") || path.starts_with("fonts/")) return Check::Read;
    return Check::Rest;
}

// A folder of the install served through a mount: every read hashed against the manifest at the moment it is read.
struct VerifiedFolder final : platform::MountedTree {
    struct Entry { core::Sha256 hash; std::uint64_t size = 0; std::atomic<bool>* checked = nullptr; };
    std::string root;
    std::map<std::string, Entry> files;
    std::map<std::string, std::vector<platform::FileInfo>> dirs;
    std::function<void(const std::string&)>* on_failure = nullptr;
    std::shared_ptr<Tally> tally;
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(std::string(relative));
        if (it == files.end()) return false;
        platform::MappedFile m;
        const std::string path = platform::join(root, relative);
        if (it->second.size != 0 && !m.open_beneath(path, root)) { if (on_failure != nullptr && *on_failure) (*on_failure)("cannot read " + path); return false; }
        const std::span<const std::uint8_t> bytes = m.bytes();
        out.assign(bytes.begin(), bytes.end());
        if (out.size() != it->second.size || !(core::sha256(out) == it->second.hash)) {
            out.clear();
            if (on_failure != nullptr && *on_failure) (*on_failure)(path + " does not match the manifest");
            return false;
        }
        if (it->second.checked != nullptr && !it->second.checked->exchange(true)) {
            tally->file_bytes.fetch_add(out.size(), std::memory_order_relaxed);
            tally->files.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    bool stat(std::string_view relative, platform::FileInfo& out) const override {
        out = platform::FileInfo{};
        if (const auto it = files.find(std::string(relative)); it != files.end()) { out.size = it->second.size; return true; }
        if (dirs.contains(std::string(relative))) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view relative, std::vector<platform::FileInfo>& out) const override {
        const auto it = dirs.find(std::string(relative));
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    }
};

// The manifest's files, each entry checked as untrusted JSON.
bool parse_listed(const Value& manifest, std::string_view dir, std::vector<Listed>& out, std::string& error) {
    const Value* files = manifest.find("files");
    if (files == nullptr || files->type() != Type::Array) { error = "manifest.json lacks files"; return false; }
    for (std::size_t i = 0; i < files->as_array().size(); ++i) {
        const Value& f = files->as_array()[i];
        const std::string where = "manifest.json file " + std::to_string(i);
        Listed l;
        std::string hash;
        if (!detail::object_at(f, where, error) || !detail::string_member(f, "path", where, l.path, error) || !detail::string_member(f, "class", where, l.cls, error) || !detail::string_member(f, "hash", where, hash, error) || !detail::size_member(f, "size", where, l.size, error)) return false;
        if (l.cls == "content") continue;
        if (!parse_hex_hash(hash, l.hash) || !detail::inside_build(l.path) || !detail::parent_step_allowed(dir, l.path)) { error = "manifest.json lists " + l.path + " badly"; return false; }
        // a bundle's executable carries the bundle's signature, which macOS checks page by page: its listed bytes are those before it
        if (const Value* sv = f.find("signed"); sv != nullptr && sv->type() == Type::Bool && sv->as_bool()) l.code_signed = true;
        l.check = check_of(l.path, l.cls);
        out.push_back(std::move(l));
    }
    return true;
}

// A file hashed one kVerifyChunk at a time with `pause_ns` after each; false when it is missing, short, long or different.
// Read the installed file below the content mounts.
bool open_listed(platform::MappedFile& m, std::string_view dir, std::string_view listed) {
    const std::string path = listed_file_path(dir, listed);
    if (listed.starts_with("../")) return m.open(path);
    return m.open_beneath(path, platform::join(dir, listed.substr(0, listed.find('/'))));
}

bool hash_paced(std::string_view dir, const Listed& l, std::int64_t pause_ns, const std::atomic<bool>* stop, std::string& error) {
    platform::MappedFile m;
    std::span<const std::uint8_t> bytes;
    if (l.size != 0) {
        if (!open_listed(m, dir, l.path)) { error = l.path + " is missing"; return false; }
        bytes = m.bytes();
    }
    core::Sha256Stream s;
    for (std::size_t at = 0; at < bytes.size(); at += static_cast<std::size_t>(kVerifyChunk)) {
        if (stop != nullptr && stop->load(std::memory_order_relaxed)) return true;
        s.update(bytes.subspan(at, std::min(static_cast<std::size_t>(kVerifyChunk), bytes.size() - at)));
        m.unload(at, static_cast<std::size_t>(kVerifyChunk));
        if (pause_ns > 0) platform::sleep_ns(pause_ns);
    }
    if (bytes.size() != l.size || !(s.finish() == l.hash)) { error = l.path + " does not match the manifest"; return false; }
    return true;
}

// A file or folder and the folders above it, each folder named by its parent once; a file given twice is one entry after sort_tree.
void add_to_tree(std::map<std::string, std::vector<platform::FileInfo>>& dirs, const std::string& path, std::uint64_t size, bool directory = false) {
    if (directory && !dirs.try_emplace(path).second) return;
    std::string child = path;
    while (true) {
        const std::string parent(platform::parent_path(child));
        const auto [at, fresh] = dirs.try_emplace(parent);
        platform::FileInfo info;
        info.name = std::string(platform::file_name(child));
        info.size = directory ? 0 : size;
        info.directory = directory;
        at->second.push_back(std::move(info));
        if (parent.empty() || !fresh) break;
        child = parent;
        directory = true;
    }
}

// a listed file of an installed package's libraries (an APK's), which loads from the package where the linker maps it
bool in_installed_package(std::string_view layout, std::string_view listed) {
    for (const LayoutForm& f : layout_forms()) if (!f.package_file(layout, listed).empty()) return true;
    return false;
}

// a library listed for another ABI of an installed multi-ABI package: not mounted in the running process's lib/<kAbi>/
bool other_installed_abi(std::string_view layout, std::string_view listed) {
    return installed_package_layout(layout) && listed.starts_with("../lib/") && !in_installed_package(layout, listed);
}

// what opens such a library: its path in the package (an iOS bundle's Frameworks), or its file name (an APK's mounted libraries)
std::string package_load_path(std::string_view layout, std::string_view listed) {
    for (const LayoutForm& f : layout_forms())
        if (std::string at = f.package_file(layout, listed); !at.empty()) return f.loads_by_path ? at : std::string(platform::file_name(listed));
    return std::string(platform::file_name(listed));
}

void sort_tree(std::map<std::string, std::vector<platform::FileInfo>>& dirs) {
    for (auto& [d, entries] : dirs) {
        std::stable_sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        entries.erase(std::unique(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name == b.name; }), entries.end());
    }
}

}  // namespace


bool rebase_game_code(std::string_view build, std::string_view base, const SigningKey& key, std::string& build_id, std::string& error, bool seal_follows, std::string* game_file) {
    const std::string dir = layout_directory(build), base_dir = layout_directory(base);
    Value m, b;
    if (!read_json(platform::join(dir, "manifest.json"), m, error) || !read_json(platform::join(base_dir, "manifest.json"), b, error)) { error = "no build manifest: " + error; return false; }
    std::string text, sig;
    if (!platform::read_text(platform::join(dir, "manifest.json"), text) || !platform::read_text(platform::join(dir, "manifest.sig"), sig) ||
        !verify_signature(key.public_hex(), std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), sig.substr(0, sig.find_first_of("\r\n")))) {
        error = "the build's manifest is not signed with this key: rebase with the key that signed it";
        return false;
    }
    Value* player = m.find("player");
    const Value* bp = b.find("player");
    std::string game = player != nullptr && player->find("game") != nullptr ? player->find("game")->as_string() : std::string();
    std::vector<std::string> next_modules;
    if (player != nullptr)
        if (const Value* ml = player->find("modules"); ml != nullptr && ml->type() == Type::Array)
            for (const Value& v : ml->as_array()) if (v.type() == Type::String && !v.as_string().empty()) next_modules.push_back(v.as_string());
    std::set<std::string> base_modules;
    if (bp != nullptr)
        if (const Value* ml = bp->find("modules"); ml != nullptr && ml->type() == Type::Array)
            for (const Value& v : ml->as_array()) if (v.type() == Type::String && !v.as_string().empty()) base_modules.insert(v.as_string());
    const Value* ident = m.find("identity");
    Value* files = m.find("files");
    if (ident == nullptr || ident->find("build") == nullptr || files == nullptr || files->type() != Type::Array) { error = "the build's manifest lacks its identity or its files"; return false; }
    if (game.empty() && next_modules.empty()) { build_id = ident->find("build")->as_string(); return true; }
    std::vector<std::string> matched_modules;
    for (const std::string& mod : next_modules)
        if (base_modules.contains(mod) && std::find(matched_modules.begin(), matched_modules.end(), mod) == matched_modules.end()) matched_modules.push_back(mod);
    std::map<std::string, std::string> earlier_patches;
    if (const Value* mp = player != nullptr ? player->find("module_patches") : nullptr; mp != nullptr && mp->type() == Type::Array)
        for (const Value& entry : mp->as_array()) {
            const std::string mod = detail::string_or_empty(entry, "module"), patch = detail::string_or_empty(entry, "patch");
            if (mod.empty() || patch.empty()) continue;
            if (std::ranges::find(matched_modules, mod) == matched_modules.end()) { error = dir + " holds " + mod + " as a diff against another code base, and " + base_dir + " ships no " + mod + ": build the game again"; return false; }
            earlier_patches[mod] = patch;
        }
    // a build without the list has a player from before module diffs, which would load the code base's module without a word
    if (const Value* known = matched_modules.empty() ? nullptr : player->find("module_patches"); !matched_modules.empty() && (known == nullptr || known->type() != Type::Array)) {
        const std::string lacks = dir + ": its player, engine " + detail::string_or_empty(*ident, "engine") + ", rebuilds no C++ module from a diff";
        if (game.empty()) { error = lacks + ": build the game again with this engine"; return false; }
        core::emit(core::Severity::Warning, "build", lacks + ", so its modules stay whole");
        matched_modules.clear();
    }
    std::string shipped;
    if (!game.empty()) {
        shipped = bp != nullptr && bp->find("game") != nullptr ? bp->find("game")->as_string() : std::string();
        if (shipped != game) { error = "the code base " + base_dir + " ships no " + game; return false; }
    } else if (matched_modules.empty()) {
        error = "the code base " + base_dir + " ships no module of this build";
        return false;
    }
    // the rebase rewrites what a bundle's signature covers, and only a Mac signs the bundle again
    for (const Exporter* x : exporters()) if (!x->check_rebase(dir, error)) return false;
    Array& list = files->as_array();
    // every diff is made before the first file changes, so a build that cannot be rebased stays as it was
    struct Rebase { std::string target, from, earlier, patch, hash; std::vector<std::uint8_t> old, diff; };
    std::vector<Rebase> rebases;
    if (!game.empty()) rebases.push_back({shipped, game, detail::string_or_empty(*player, "game_patch"), {}, {}, {}, {}});
    std::sort(matched_modules.begin(), matched_modules.end());
    for (const std::string& mod : matched_modules) {
        const auto it = earlier_patches.find(mod);
        rebases.push_back({mod, mod, it != earlier_patches.end() ? it->second : std::string(), {}, {}, {}, {}});
    }
    for (Rebase& r : rebases) {
        std::vector<std::uint8_t> next;
        if (const std::string from = platform::join(dir, r.from); !platform::read_file(from, next)) return cannot_read(from, error);
        if (const std::string old = platform::join(base_dir, r.target); !platform::read_file(old, r.old)) return cannot_read(old, error, old + ", which the code base's manifest names");
        if (!r.earlier.empty()) {
            std::vector<std::uint8_t> before, rebuilt;
            if (const std::string diff = platform::join(dir, r.earlier); !platform::read_file(diff, before)) return cannot_read(diff, error, diff + ", the build's own diff");
            if (std::string why; !binary_patch(next, before, rebuilt, why)) { error = "the build's own diff " + platform::join(dir, r.earlier) + " does not apply: " + why; return false; }
            next = std::move(rebuilt);
        }
        if (r.old == next) continue;
        r.diff = binary_diff(r.old, next);
        if (r.diff.empty()) { error = platform::join(base_dir, r.target) + " is too large to diff"; return false; }
        r.patch = r.target + ".patch";
        r.hash = core::sha256(next).hex();
    }
    if (!game.empty()) {
        if (game_file != nullptr) *game_file = game;
    }
    Array mod_patches;
    for (const Rebase& r : rebases) {
        const std::string patch = r.target + ".patch";
        if (r.diff.empty()) (void)platform::remove_file(platform::join(dir, patch));
        else if (!platform::write_file(platform::join(dir, patch), r.diff)) { error = "cannot write " + patch; return false; }
        if (!platform::write_file(platform::join(dir, r.target), r.old)) { error = "cannot write " + r.target; return false; }
        std::erase_if(list, [&](const Value& f) { return detail::string_or_empty(f, "path") == patch; });
        const Value* base_entry = nullptr;
        if (const Value* bf = b.find("files"); bf != nullptr && bf->type() == Type::Array)
            for (const Value& f : bf->as_array())
                if (const Value* sv = f.find("signed"); detail::string_or_empty(f, "path") == r.target && sv != nullptr && sv->type() == Type::Bool && sv->as_bool()) base_entry = &f;
        for (Value& f : list)
            if (detail::string_or_empty(f, "path") == r.target) {
                // a signed base library is listed as the base lists it: by its bytes before the signature
                const Value* sv = f.find("signed");
                const bool marked = sv != nullptr && sv->type() == Type::Bool && sv->as_bool();
                const bool as_base = marked && base_entry != nullptr && base_entry->find("hash") != nullptr && base_entry->find("size") != nullptr;
                f.set("size", as_base ? *base_entry->find("size") : Value(static_cast<std::uint64_t>(r.old.size())));
                f.set("hash", as_base ? *base_entry->find("hash") : Value(core::sha256(r.old).hex()));
            }
        if (!r.diff.empty()) list.emplace_back(Object{{"path", Value(patch)}, {"class", Value("code")}, {"size", Value(static_cast<std::uint64_t>(r.diff.size()))}, {"hash", Value(core::sha256(r.diff).hex())}});
        if (r.target == game) {
            player->set("game_patch", Value(r.patch));
            player->set("game_hash", Value(r.hash));
        } else if (!r.diff.empty()) {
            mod_patches.emplace_back(Object{{"module", Value(r.target)}, {"patch", Value(r.patch)}, {"hash", Value(r.hash)}});
        }
    }
    if (!matched_modules.empty()) player->set("module_patches", Value(std::move(mod_patches)));
    std::sort(list.begin(), list.end(), [](const Value& x, const Value& y) { return detail::string_or_empty(x, "path") < detail::string_or_empty(y, "path"); });
    Value& identity = *m.find("identity");
    identity.set("code", Value(class_hash(*m.find("files"), "code")));
    identity.set("build", Value(""));
    build_id = core::sha256(core::json::write(m)).hex();
    identity.set("build", Value(build_id));
    const std::string out = core::json::write(m) + "\n";
    const std::string signature = key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(out.data()), out.size())) + "\n";
    if (!platform::write_text(platform::join(dir, "manifest.json"), out) || !platform::write_text(platform::join(dir, "manifest.sig"), signature)) { error = "cannot write the manifest into " + dir; return false; }
    // the platform's packaging around the layout follows the new manifest (a bundle's Info.plist and signature)
    std::vector<std::string> warnings;
    for (const Exporter* x : exporters()) if (!x->rebased(dir, build_id, seal_follows, warnings, error)) return false;
    for (const std::string& w : warnings) core::emit(core::Severity::Warning, "build", w);
    return true;
}

namespace {

bool parse_engine_semver(std::string_view engine, std::uint64_t& major, std::uint64_t& minor, std::uint64_t& patch) noexcept {
    if (engine.empty()) return false;
    const std::size_t meta = engine.find_first_of("+-");
    const std::string_view core_ver = meta == std::string_view::npos ? engine : engine.substr(0, meta);
    const std::size_t dot1 = core_ver.find('.');
    if (dot1 == std::string_view::npos || dot1 == 0) return false;
    const std::size_t dot2 = core_ver.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos || dot2 <= dot1 + 1 || dot2 + 1 >= core_ver.size()) return false;
    if (core_ver.find('.', dot2 + 1) != std::string_view::npos) return false;
    const auto parse_u64 = [](std::string_view sv, std::uint64_t& out) noexcept {
        if (sv.empty()) return false;
        for (char c : sv) if (c < '0' || c > '9') return false;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
        return ec == std::errc() && ptr == sv.data() + sv.size();
    };
    return parse_u64(core_ver.substr(0, dot1), major) &&
           parse_u64(core_ver.substr(dot1 + 1, dot2 - dot1 - 1), minor) &&
           parse_u64(core_ver.substr(dot2 + 1), patch);
}

bool macho_bytes(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() < 4) return false;
    const std::uint32_t m = static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
                            (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
    return m == 0xfeedfaceu || m == 0xcefaedfeu || m == 0xfeedfacfu || m == 0xcffaedfeu ||
           m == 0xcafebabeu || m == 0xbebafecau || m == 0xcafebabfu || m == 0xbfbafecau;
}

bool path_overlaps(const std::string& a, const std::string& b) {
    if (a == b) return true;
    const std::string ap = a.ends_with('/') ? a : a + "/";
    const std::string bp = b.ends_with('/') ? b : b + "/";
    return b.starts_with(ap) || a.starts_with(bp);
}

bool has_symlink_under(const std::string& dir, std::string& offending) {
    if (platform::is_link(dir)) { offending = dir; return true; }
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return false;
    for (const platform::FileInfo& e : entries) {
        if (e.name.empty() || e.name == "." || e.name == "..") continue;
        const std::string full = platform::join(dir, e.name);
        if (e.link || platform::is_link(full)) { offending = full; return true; }
        if (e.directory && has_symlink_under(full, offending)) return true;
    }
    return false;
}

bool copy_build_tree(const std::string& from, const std::string& to, std::string& error) {
    if (!platform::create_directories(to)) { error = "cannot create " + to; return false; }
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(from, entries)) { error = "cannot list " + from; return false; }
    std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& x, const platform::FileInfo& y) { return x.name < y.name; });
    for (const platform::FileInfo& e : entries) {
        if (e.name.empty() || e.name.starts_with(".jage-build")) continue;
        const std::string src = platform::join(from, e.name);
        const std::string dst = platform::join(to, e.name);
        if (e.directory) {
            if (!copy_build_tree(src, dst, error)) return false;
        } else {
            if (!platform::copy_file(src, dst)) { error = "cannot copy " + src + " to " + dst; return false; }
            if (platform::is_executable(src) && !platform::set_executable(dst)) { error = "cannot mark " + dst + " executable"; return false; }
        }
    }
    return true;
}

std::string fnv64_hex(std::span<const std::uint8_t> bytes) {
    const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(core::fnv1a64(sv)));
    return buf;
}

bool read_pack_content_file(const std::string& layout, const Value& m, std::string_view virtual_path,
                            std::vector<std::uint8_t>& out, bool& found, bool& encrypted, std::string& error) {
    out.clear();
    found = false;
    encrypted = false;
    const Value* content = m.find("content");
    const Value* packs = m.find("packs");
    if (content == nullptr || content->type() != Type::Array || packs == nullptr || packs->type() != Type::Array) return false;
    std::string hash_hex;
    std::int64_t index = -1;  // of the pack in the manifest's list
    for (const Value& c : content->as_array()) {
        if (detail::string_or_empty(c, "path") != virtual_path) continue;
        hash_hex = detail::string_or_empty(c, "hash");
        if (const Value* at = c.find("pack"); at != nullptr && at->is_number()) index = at->as_int();
        found = true;
        break;
    }
    if (!found) return false;
    const Array& list = packs->as_array();
    const std::string pack_path = index >= 0 && static_cast<std::size_t>(index) < list.size() ? detail::string_or_empty(list[static_cast<std::size_t>(index)], "file") : std::string();
    if (pack_path.empty() || !detail::inside_build(pack_path)) { error = "the manifest names no pack file for " + std::string(virtual_path); return false; }
    if (const Value* enc = list[static_cast<std::size_t>(index)].find("encrypted"); enc != nullptr && enc->type() == Type::Bool && enc->as_bool()) encrypted = true;
    if (encrypted) return false;
    core::Sha256 h;
    auto parse_sha256_hex = [](std::string_view hex, core::Sha256& out) noexcept {
        if (hex.size() != 64u) return false;
        auto nib = [](char c) noexcept -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (std::size_t i = 0; i < 32u; ++i) {
            const int hi = nib(hex[2u * i]), lo = nib(hex[2u * i + 1u]);
            if (hi < 0 || lo < 0) return false;
            out.bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
        return true;
    };
    if (!parse_sha256_hex(hash_hex, h)) { error = "invalid hash for " + std::string(virtual_path); return false; }
    Pack pack;
    if (!pack.open(listed_file_path(layout, pack_path), error)) return false;
    const PackEntry* entry = pack.find(h);
    if (entry == nullptr) { error = std::string(virtual_path) + " is missing from pack " + pack_path; return false; }
    if (entry->encrypted) { encrypted = true; return false; }
    return pack.read(*entry, nullptr, out, error);
}

bool check_runtime_manifest(const std::string& rt_root, const std::vector<std::string>& own_files, std::string& error) {
    std::string link_path;
    if (has_symlink_under(rt_root, link_path)) {
        error = "the runtime folder contains a symbolic link at " + link_path + ": refuse to sign unverified links into a release";
        return false;
    }
    std::set<std::string, std::less<>> actual(own_files.begin(), own_files.end());

    // the runtime of an export package is in the package's own list
    if (platform::file_name(rt_root) == kExportRuntimeFolder) {
        const std::string pkg_root(platform::parent_path(rt_root));
        const std::string index_path = platform::join(pkg_root, std::string(kExportIndex));
        if (!pkg_root.empty() && platform::exists(index_path)) {
            std::string idx_text;
            ExportManifest em;
            if (!platform::read_text(index_path, idx_text) || !read_export_manifest(idx_text, em, error)) {
                error = "the runtime export manifest " + index_path + " is invalid: " + error;
                return false;
            }
            std::set<std::string, std::less<>> listed;
            const std::string prefix = std::string(kExportRuntimeFolder) + "/";
            for (const ExportFile& ef : em.files) {
                if (!ef.path.starts_with(prefix)) continue;
                const std::string rel = ef.path.substr(prefix.size());
                listed.insert(rel);
                std::vector<std::uint8_t> bytes;
                if (!platform::read_file(platform::join(rt_root, rel), bytes)) {
                    error = "the runtime folder is missing " + rel + " named in " + index_path;
                    return false;
                }
                if (bytes.size() != ef.size || core::sha256(bytes).hex() != ef.sha256) {
                    error = "runtime file " + rel + " does not match " + index_path + ": refusing to sign tampered runtime";
                    return false;
                }
            }
            for (const std::string& f : actual) {
                if (!listed.contains(f)) {
                    error = "runtime folder contains unlisted file " + f + " absent from " + index_path;
                    return false;
                }
            }
        }
    }

    return true;
}

// The manifest, every pack and every derived blob of the build against what this engine, the runtime's own, reads and makes.
bool check_formats(const std::string& src_layout, const Value& m, std::string& error) {
    const std::string mfmt = detail::string_or_empty(m, "format");
    if (mfmt != "jage-build") { error = "unsupported build manifest format '" + mfmt + "'"; return false; }
    const Value* mver = m.find("version");
    if (mver == nullptr || !mver->is_number() || mver->as_int() != kManifestVersion) {
        error = "manifest.json version is not supported by this runtime (expected " + std::to_string(kManifestVersion) + ")";
        return false;
    }
    if (const Value* packs = m.find("packs"); packs != nullptr && packs->type() == Type::Array)
        for (const Value& pk : packs->as_array()) {
            const std::string file = detail::string_or_empty(pk, "file");
            Pack pack;
            std::string why = "it lies outside the build";
            if (file.empty() || !detail::inside_build(file) || !pack.open(listed_file_path(src_layout, file), why)) {
                error = "the pack " + (file.empty() ? detail::string_or_empty(pk, "name") + ", for which the manifest names no file," : file) + " of the build cannot be read" + (file.empty() ? std::string() : ": " + why);
                return false;
            }
        }
    if (const Value* derived = m.find("derivations"); derived != nullptr && derived->type() == Type::Array)
        for (const Value& d : derived->as_array()) {
            const std::string name = detail::string_or_empty(d, "deriver");
            const Value* version = d.find("version");
            if (version != nullptr && version->is_number() && version->as_int() == static_cast<std::int64_t>(deriver_version(name))) continue;
            error = "the build's " + name + " data is of version " + (version != nullptr && version->is_number() ? std::to_string(version->as_int()) : std::string("?")) + " and this engine makes version " +
                    std::to_string(deriver_version(name)) + ": build the game again; jage patch estimate --changed-deriver " + name + " tells what that costs";
            return false;
        }
    return true;
}

bool resolve_framework_flag(const std::string& src_layout, const Value& m, const Value& player, const Value& files, const std::string& role,
                            bool& framework, std::string& error) {
    framework = false;
    if (role == "server") return true;
    if (const Value* fw_flag = m.find("framework"); fw_flag != nullptr) {
        if (fw_flag->type() != Type::Bool) {
            error = "the build's manifest has a non-boolean 'framework' field";
            return false;
        }
        framework = fw_flag->as_bool();
        return true;
    }
    const auto is_fw_asm = [](std::string_view pth) {
        return pth == "Jage.Framework.dll" || pth.ends_with("/Jage.Framework.dll") || pth.ends_with("\\Jage.Framework.dll");
    };
    if (const Value* asms = player.find("assemblies"); asms != nullptr && asms->type() == Type::Array) {
        for (const Value& a : asms->as_array()) {
            if (a.type() == Type::String && is_fw_asm(a.as_string())) { framework = true; return true; }
        }
    }
    if (files.type() == Type::Array) {
        for (const Value& f : files.as_array()) {
            if (is_fw_asm(detail::string_or_empty(f, "path"))) { framework = true; return true; }
        }
    }
    std::vector<std::uint8_t> proj_bytes;
    bool found = false, encrypted = false;
    std::string perr;
    if (read_pack_content_file(src_layout, m, "project.json", proj_bytes, found, encrypted, perr)) {
        Value proj;
        core::json::ParseError pe;
        if (core::json::parse({reinterpret_cast<const char*>(proj_bytes.data()), proj_bytes.size()}, proj, pe) && proj.type() == Type::Object) {
            if (const Value* settings = proj.find("settings"); settings != nullptr && settings->type() == Type::Object) {
                if (const Value* enabled = settings->find("framework"); enabled != nullptr && enabled->type() == Type::Bool) {
                    framework = enabled->as_bool();
                }
            }
            return true;
        }
    }
    error = "the build's manifest lacks 'framework' and cannot determine from its assemblies or project.json whether Jage.Framework is enabled: rebuild with this engine";
    return false;
}

bool holds_shader_pack(const Value& m) {
    if (const Value* content = m.find("content"); content != nullptr && content->type() == Type::Array)
        for (const Value& c : content->as_array())
            if (detail::string_or_empty(c, "path").starts_with("cache/shaders/")) return true;
    if (const Value* packs = m.find("packs"); packs != nullptr && packs->type() == Type::Array)
        for (const Value& pk : packs->as_array())
            if (detail::string_or_empty(pk, "name").find("shaders") != std::string::npos) return true;
    return false;
}

struct ShaderFile { std::string hash, key; };  // the SHA-256 the manifest lists, the FNV-1a a shader key takes
using ShaderFiles = std::map<std::string, ShaderFile, std::less<>>;

// A shipped player compiles nothing: the pack answers the new runtime only while the engine's shader files and the engine's own part of every key are those it was made of.
bool check_shader_pack(const std::string& src_layout, const std::string& rt_root, const Value& m, std::map<std::string, std::string, std::less<>> built, const ShaderFiles& now, std::string& error) {
    const std::string again = ": build the game again, so its shader pack matches the new runtime";
    std::vector<std::uint8_t> bytes;
    bool found = false, encrypted = false;
    std::string why;
    // a client without shader sources names them in its pack
    if (read_pack_content_file(src_layout, m, kEngineShaders, bytes, found, encrypted, why)) {
        Value list;
        core::json::ParseError pe;
        const Value* listed = core::json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, list, pe) ? list.find("files") : nullptr;
        if (listed == nullptr || listed->type() != Type::Array) { error = std::string(kEngineShaders) + " of the build is malformed" + again; return false; }
        for (const Value& f : listed->as_array()) built.emplace(detail::string_or_empty(f, "path"), detail::string_or_empty(f, "hash"));
    } else if (found) {
        error = "nobody can tell which shaders the build's pack was made of: " + (encrypted ? std::string("it is encrypted") : why) + again;
        return false;
    }
    for (const std::string_view table : {shaders::kRequestIndexFile, shaders::kGlesRequestIndexFile})
        if (read_pack_content_file(src_layout, m, "cache/shaders/" + std::string(table), bytes, found, encrypted, why) && !shaders::reads_request_index(bytes, why)) {
            error = "this engine does not read the request table of the build's shader pack (" + why + ")" + again;
            return false;
        }
    for (const auto& [pth, hash] : built) {
        const auto it = now.find(pth);
        if (it == now.end()) { error = "the runtime at " + rt_root + " has no engine shader " + pth + ", which the build's shader pack was made of" + again; return false; }
        // the splash's compiled stages are the platform's form in a build; the splash's sources, which they are made of, are compared
        if (it->second.hash != hash && !pth.starts_with("shaders/splash/precompiled/")) { error = "the runtime at " + rt_root + " changes the engine shader " + pth + again; return false; }
    }
    if (!built.empty())
        for (const auto& [pth, file] : now)
            if (!built.contains(pth)) { error = "the runtime at " + rt_root + " adds the engine shader " + pth + again; return false; }
    if (!read_pack_content_file(src_layout, m, "cache/shaders/" + std::string(shaders::kKeyInputsFile), bytes, found, encrypted, why)) {
        error = "nobody can tell which shaders the build's pack was made of: " + (!found ? std::string("it records no key inputs") : encrypted ? std::string("it is encrypted") : why) + again;
        return false;
    }
    std::vector<shaders::KeyInputs> entries;
    if (!shaders::read_key_inputs_file({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, entries)) { error = "the key inputs of the build's shader pack are malformed" + again; return false; }
    for (const shaders::KeyInputs& e : entries) {
        if (!shaders::key_versions_current(e, why)) { error = "the build's shader pack is of another shader compiler (" + why + ")" + again; return false; }
        for (const shaders::KeyInput& in : e.inputs) {
            if (!in.name.starts_with("source lib:")) continue;
            const std::string rel = "shaders/" + in.name.substr(11);
            const auto it = now.find(rel);
            if (it == now.end() || it->second.key != in.value) { error = "the runtime at " + rt_root + (it == now.end() ? " has no engine shader " : " changes the engine shader ") + rel + ", which the build's shader pack was made of" + again; return false; }
        }
    }
    return true;
}

struct StageCleanup {
    std::string dir;
    ~StageCleanup() {
        if (platform::exists(dir)) (void)platform::remove_directory(dir);
    }
};

bool application_folder(std::string_view path) noexcept { return path.ends_with(".app"); }

// The folder that holds the symbols of the build with this id: `named`, else the one beside the folder the build was written into, which for an application is the one around it.
std::string symbols_folder(const std::string& build, std::string_view named, const std::string& id) {
    if (!named.empty()) return platform::normalize(named);
    const std::string parent(platform::parent_path(build)), beside = platform::join(parent, "symbols"), above = platform::join(std::string(platform::parent_path(parent)), "symbols");
    if (!application_folder(build) || platform::is_directory(platform::join(beside, id))) return beside;
    return platform::is_directory(platform::join(above, id)) || platform::exists(platform::join(parent, kOutMarker)) ? above : beside;
}

// The symbols of the updated build under its id: the game's, copied since the build before is out with its players, and the new player's.
bool copy_symbols(const std::string& store, const std::vector<std::string>& player, const std::string& before, RuntimeUpdateReport& report, std::string& error) {
    std::vector<std::string> from;
    std::vector<platform::FileInfo> entries;
    if (report.after_build != report.before_build && platform::is_directory(before)) {
        if (!platform::list_directory(before, entries)) { error = "cannot list " + before; return false; }
        for (const platform::FileInfo& e : entries)
            if (!e.name.starts_with("jage-player.")) from.push_back(platform::join(before, e.name));
    }
    from.insert(from.end(), player.begin(), player.end());
    if (from.empty()) return true;
    if (!platform::confinement_admits_write(store, error)) return false;
    for (const std::string& f : from)
        if (std::string stored; !store_symbols(f, store, report.after_build, stored, error)) return false;
    report.symbols = platform::join(store, report.after_build);
    return true;
}

}  // namespace

Value RuntimeUpdateReport::json() const {
    Array w;
    for (const std::string& item : warnings) w.emplace_back(item);
    return Value(Object{{"before_build", Value(before_build)}, {"after_build", Value(after_build)},
                        {"before_engine", Value(before_engine)}, {"after_engine", Value(after_engine)},
                        {"platform", Value(platform)}, {"runtime_files", Value(runtime_files)},
                        {"updated_files", Value(updated_files)}, {"runtime_bytes", Value(runtime_bytes)},
                        {"changed_bytes", Value(changed_bytes)}, {"symbols", Value(symbols)}, {"warnings", Value(std::move(w))}});
}

bool update_build_runtime(std::string_view build, std::string_view runtime_dir, std::string_view out,
                          const SigningKey& key, RuntimeUpdateReport& report, std::string& error, bool seal_follows, std::string_view symbols_dir) {
    report = RuntimeUpdateReport{};
    const std::string src_root = platform::normalize(build);
    const std::string rt_root = platform::normalize(runtime_dir);
    if (!platform::is_directory(src_root)) { error = "no build folder at " + src_root; return false; }
    if (!platform::is_directory(rt_root)) { error = "no player runtime folder at " + rt_root; return false; }
    const std::string src_layout = layout_directory(src_root);
    if (const std::string app = src_layout == src_root ? bundle_of_layout(src_root) : std::string(); !app.empty()) { error = src_root + " is the inside of an application: name " + app + " itself"; return false; }
    Value m, rt;
    if (!read_json(platform::join(src_layout, "manifest.json"), m, error)) { error = "no build manifest: " + error; return false; }
    std::string text, sig;
    if (!platform::read_text(platform::join(src_layout, "manifest.json"), text) || !platform::read_text(platform::join(src_layout, "manifest.sig"), sig) ||
        !verify_signature(key.public_hex(), std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), sig.substr(0, sig.find_first_of("\r\n")))) {
        error = "the build's manifest is not signed with this key: update the runtime with the key that signed it";
        return false;
    }
    Value* ident = m.find("identity");
    Value* files = m.find("files");
    Value* player = m.find("player");
    if (ident == nullptr || ident->type() != Type::Object || files == nullptr || files->type() != Type::Array || player == nullptr || player->type() != Type::Object) {
        error = "the build's manifest lacks identity, player or files";
        return false;
    }
    const std::string plat = detail::string_or_empty(*ident, "platform");
    if (plat.empty()) { error = "the build's manifest names no platform"; return false; }
    const Exporter* exporter = exporter_for(plat, error);
    if (exporter == nullptr) return false;
    if (exporter->family() != "desktop") {
        error = "runtime-only update applies to desktop builds (macos, linux, windows), not " + plat;
        return false;
    }
    for (const Exporter* x : exporters()) if (!x->check_rebase(src_layout, error)) return false;
    if (!read_json(platform::join(rt_root, "runtime.json"), rt, error) || rt.type() != Type::Object) {
        error = "no player runtime.json at " + rt_root + (error.empty() ? std::string() : ": " + error);
        return false;
    }
    const std::string rt_plat = detail::string_or_empty(rt, "platform");
    if (rt_plat != plat) { error = "the runtime at " + rt_root + " is for " + (rt_plat.empty() ? std::string("unknown") : rt_plat) + ", not " + plat; return false; }
    if (const std::string format = detail::string_or_empty(rt, "format"); !format.empty() && format != "jage-runtime") { error = "unsupported runtime.json format '" + format + "'"; return false; }

    const std::string before_engine = detail::string_or_empty(*ident, "engine");
    const std::string after_engine = runtime_engine_name(rt);
    std::uint64_t b_maj = 0, b_min = 0, b_pat = 0, a_maj = 0, a_min = 0, a_pat = 0;
    if (!parse_engine_semver(before_engine, b_maj, b_min, b_pat)) {
        error = "the build's manifest has an unparseable engine version '" + before_engine + "'";
        return false;
    }
    if (!parse_engine_semver(after_engine, a_maj, a_min, a_pat)) {
        error = "the runtime at " + rt_root + " has an unparseable engine version '" + after_engine + "'";
        return false;
    }
    if (std::tie(a_maj, a_min, a_pat) < std::tie(b_maj, b_min, b_pat)) {
        error = "engine " + after_engine + " is older than the build's engine " + before_engine + ": runtime updates do not downgrade";
        return false;
    }
    const std::string game = detail::string_or_empty(*player, "game");
    const Value* mods = player->find("modules");
    const bool has_native_code = !game.empty() || (mods != nullptr && mods->type() == Type::Array && !mods->as_array().empty());
    if (b_maj != a_maj) {
        error = "engine " + after_engine + " changes the major version from " + before_engine + ": rebuild the game against the new engine";
        return false;
    }
    if (has_native_code && b_min != a_min) {
        error = "engine " + after_engine + " changes the minor version from " + before_engine + " and breaks the game module ABI: rebuild game code against the new engine";
        return false;
    }

    if (platform::exists(platform::join(src_layout, kScreensaverMarker))) {
        error = "the build " + src_root + " is a screensaver as well, whose own program an update does not reach: build it again with --screensaver and the new engine";
        return false;
    }
    // what the build's packs were made with is compared with this engine, so this engine has to be the runtime's
    if (const Value* packs = m.find("packs"); packs != nullptr && packs->type() == Type::Array && !packs->as_array().empty()) {
        if (const std::string ours = std::string(core::version_name()) + "+" + core::engine_key(); after_engine != ours) {
            error = "the runtime at " + rt_root + " is of engine " + after_engine + " and this jage is " + ours + ": update the build with the jage of the runtime's engine";
            return false;
        }
        if (const Value* content = m.find("content"); m.find("derivations") == nullptr && content != nullptr && content->type() == Type::Array && !content->as_array().empty())
            report.warnings.push_back("the build was made by an engine that recorded no derivations, so nobody checked that " + after_engine + " still reads its meshes, textures and sounds: play the updated build before it ships");
    }
    if (!check_formats(src_layout, m, error)) return false;

    const std::string symbols_store = symbols_folder(src_root, symbols_dir, detail::string_or_empty(*ident, "build")), symbols = platform::join(symbols_store, detail::string_or_empty(*ident, "build"));
    if (!game.empty() && !platform::is_directory(symbols)) {
        const std::string lacks = "no symbols of build " + detail::string_or_empty(*ident, "build").substr(0, 12) + " in " + symbols_store;
        if (!symbols_dir.empty()) { error = lacks; return false; }
        report.warnings.push_back(lacks + ", so a crash report of the updated game names no function of it: --symbols <folder> names the folder that holds them");
    }

    const bool release = detail::string_or_empty(m, "signing") == "release";
    const std::string baked_key = detail::string_or_empty(rt, "manifest_key");
    if (release && !baked_key.empty() && baked_key != key.public_hex()) {
        error = "the runtime at " + rt_root + " trusts release key " + baked_key + ", not " + key.public_hex();
        return false;
    }
    if (!release && !baked_key.empty() && baked_key != SigningKey::development().public_hex()) {
        error = "the runtime at " + rt_root + " trusts release key " + baked_key + ", not the development key";
        return false;
    }
    const bool has_out = !out.empty() && platform::normalize(out) != src_root;
    const std::string dst_root = has_out ? platform::normalize(out) : src_root;
    if (has_out) {
        if (application_folder(src_root) != application_folder(dst_root)) {
            error = application_folder(src_root) ? "the build " + src_root + " is an application, so --out names one too: " + dst_root + ".app" : "--out " + dst_root + " names an application, and the build " + src_root + " is a folder";
            return false;
        }
        if (path_overlaps(src_root, dst_root)) {
            error = "the output folder " + dst_root + " overlaps the source build folder " + src_root;
            return false;
        }
        if (platform::exists(dst_root)) {
            if (!platform::is_directory(dst_root)) {
                error = "the output path " + dst_root + " already exists and is not an empty folder";
                return false;
            }
            std::vector<platform::FileInfo> existing;
            if (!platform::list_directory(dst_root, existing)) { error = "cannot list " + dst_root; return false; }
            for (const platform::FileInfo& e : existing) {
                if (!e.name.empty() && e.name != "." && e.name != "..") {
                    error = "the output folder " + dst_root + " is not empty: pass a new or empty folder to --out";
                    return false;
                }
            }
        }
    }

    // a build that writes into the folder now, whose lock lies beside an application, not in it
    const std::string lock_folder = application_folder(src_root) ? std::string(platform::parent_path(src_root)) : src_root;
    platform::FileLock build_lock;
    if (!has_out && lock_folder == src_root) {
        if (!lock_out(build_lock, src_root, error)) return false;
    } else if (const std::string path = platform::join(lock_folder, kOutLock); platform::exists(path)) {
        bool busy = false;
        if (!build_lock.acquire(path, &busy) && busy) { error = "another build is writing into " + lock_folder + ": let it end"; return false; }
    }

    const bool bundle = src_layout != src_root;
    const std::string role = detail::string_or_empty(*player, "role");
    const bool server = role == "server";
    bool framework = false;
    if (!resolve_framework_flag(src_layout, m, *player, *files, role, framework, error)) return false;

    const Value* asms = player->find("assemblies");
    const bool has_assemblies = asms != nullptr && asms->type() == Type::Array && !asms->as_array().empty();
    bool has_il = server || (has_assemblies && game.empty());
    const bool shader_pack = !server && holds_shader_pack(m);
    // the pages of the packs were baked from the build's fonts and its shader pack from the build's shader files: both stay as they are
    const auto stays = [&](std::string_view pth) { return pth.starts_with("fonts/") || (shader_pack && engine_shader(pth)); };
    std::map<std::string, std::string, std::less<>> old_runtime_hashes, built_shaders;
    std::set<std::string, std::less<>> other_paths;
    std::string app_name;
    bool bundle_signed_all = false, has_sources = false;
    for (const Value& f : files->as_array()) {
        const std::string pth = detail::string_or_empty(f, "path");
        if (detail::string_or_empty(f, "class") != "runtime") { other_paths.insert(pth); continue; }
        has_sources = has_sources || (engine_shader(pth) && shader_source(pth));
        if (shader_pack && engine_shader(pth)) built_shaders.emplace(pth, detail::string_or_empty(f, "hash"));
        if (stays(pth)) continue;
        old_runtime_hashes.emplace(pth, detail::string_or_empty(f, "hash"));
        if (pth.starts_with("dotnet/") || pth.starts_with("csharp/")) has_il = true;
        if (bundle && pth.starts_with("../MacOS/")) {
            const std::string name = pth.substr(9);
            if (!name.ends_with(".dylib")) app_name = name;
            else if (const Value* sv = f.find("signed"); sv != nullptr && sv->type() == Type::Bool && sv->as_bool()) bundle_signed_all = true;
        }
    }
    if (bundle && app_name.empty()) { error = "the macOS bundle manifest names no player executable under ../MacOS/"; return false; }

    std::vector<std::string> own_files;
    if (!list_files(rt_root, "", own_files, error) || !check_runtime_manifest(rt_root, own_files, error)) return false;
    const ExportRuntime source_runtime{{}, rt_root, rt};
    std::vector<std::pair<std::string, std::string>> runtime_files;
    std::vector<std::string> player_symbols;
    if (!runtime_sources(source_runtime, plat, RuntimeSide{server, framework, has_il, false}, runtime_files, player_symbols, error)) return false;

    struct StagedRuntime {
        std::string path;
        std::vector<std::uint8_t> bytes;
        core::Sha256 hash;
        bool executable = false;
        bool code_signed = false;
        std::optional<core::Sha256> engine_program{};
    };
    std::vector<StagedRuntime> staged;
    std::set<std::string, std::less<>> staged_paths;
    ShaderFiles new_shaders;
    const std::string product = detail::string_or_empty(*ident, "product");
    // the program keeps its name: the game's, or the player's in a folder of an older engine
    std::string program = app_program_file(product, plat);
    if (!old_runtime_hashes.contains(program)) program = plat == "windows" ? "jage-player.exe" : "jage-player";
    std::size_t players = 0;
    for (const auto& [rel, source] : runtime_files) {
        if (rel == "runtime.json" || rel == "runtime-notices.json" || (!has_il && (rel.starts_with("dotnet/") || rel.starts_with("csharp/")))) continue;
        if (plat == "linux" && rel.starts_with("sysroot/")) continue;
        // an upscaler's library only where the build chose it
        if (rel == "libxess.dll" && !old_runtime_hashes.contains(rel)) continue;
        if (rel == kSaverProgram) continue;
        // Windows' own Direct3D 12 where the build brought none
        if (rel == detail::kDirect3DRuntime && !old_runtime_hashes.contains(rel)) continue;
        // nor a shader source where the build left them out
        if (!shader_pack && !has_sources && engine_shader(rel) && (shader_source(rel) || rel.starts_with("shader-dependencies/"))) continue;
        StagedRuntime sr;
        if (!platform::read_file(source, sr.bytes)) return cannot_read(source, error);
        if (stays(rel)) {
            if (engine_shader(rel)) new_shaders.emplace(rel, ShaderFile{core::sha256(sr.bytes).hex(), fnv64_hex(sr.bytes)});
            if (const std::string info = rel + std::string(kFunctionInfo); built_shaders.contains(info)) {
                if (!function_info(source, sr.bytes, error)) return false;
                new_shaders.emplace(info, ShaderFile{core::sha256(sr.bytes).hex(), {}});
            }
            continue;
        }
        sr.executable = rel == "jage-player" || rel == "jage-player.exe";
        sr.path = plat == "macos" && bundle && rel.find('/') == std::string::npos && (sr.executable || rel.ends_with(".dylib")) ? "../MacOS/" + (sr.executable ? app_name : rel) : sr.executable ? program : rel;
        if (other_paths.contains(sr.path)) { error = "runtime file " + sr.path + " collides with a file of the game"; return false; }
        if (!staged_paths.insert(sr.path).second) continue;
        if (!server && is_native_image(sr.bytes)) {
            std::vector<std::string> names;
            server_only_marks(sr.bytes, names);
            if (!names.empty()) { error = "a client build holds no server code, and " + rel + " of the runtime at " + rt_root + " holds the server-only library " + names.front(); return false; }
        }
        if (plat == "macos" && bundle) sr.code_signed = sr.executable || (bundle_signed_all && macho_bytes(sr.bytes));
        if (plat == "windows" && sr.executable && !old_runtime_hashes.contains(detail::kDirect3DRuntime) && !detail::use_system_direct3d(sr.bytes, error)) { error = source + ": " + error; return false; }
        if (plat == "windows" && sr.executable && detail::is_windows_program(sr.bytes)) {
            // the icon and the texts of the program it replaces; one of an older engine has the name alone
            std::vector<std::uint8_t> before;
            detail::ProgramIdentity identity;
            if (!platform::read_file(platform::join(src_layout, sr.path), before)) return cannot_read(platform::join(src_layout, sr.path), error);
            sr.engine_program = core::sha256(sr.bytes);
            if (!detail::read_program_identity(before, identity)) identity = {product, {}, detail::string_or_empty(*ident, "version"), {}, sr.path, {}};
            if (identity.icons.empty() && !app_icon_pngs({}, AppSettings{}, detail::kProgramIconSizes, identity.icons, error)) return false;
            if (!detail::write_program_identity(sr.bytes, identity, error)) { error = source + ": " + error; return false; }
        }
        if (sr.executable) {
            ++players;
            if (release && baked_key.empty() && !write_player_key(sr.bytes, key.public_hex(), error)) { error = "the player " + source + " takes no release key: " + error; return false; }
        }
        sr.hash = core::sha256(sr.bytes);
        staged.push_back(std::move(sr));
    }
    if (players == 0) { error = "the runtime at " + rt_root + " holds no player executable"; return false; }
    if (shader_pack && !check_shader_pack(src_layout, rt_root, m, built_shaders, new_shaders, error)) return false;

    // Stage into a sibling folder before swapping so a failure mid-update never damages the source build.
    const std::string tag = core::sha256(src_root + "\n" + rt_root + "\n" + dst_root).hex().substr(0, 12);
    const std::string dst_parent(platform::parent_path(dst_root));
    if (!dst_parent.empty() && !platform::create_directories(dst_parent)) {
        error = "cannot create parent directory " + dst_parent;
        return false;
    }
    // the staged build has its final name: an application is sealed as <Name>.app
    const std::string stage_root = platform::join(dst_parent, ".jage-rt-stage-" + tag), stage_dir = platform::join(stage_root, std::string(platform::file_name(dst_root)));
    if (platform::exists(stage_root)) (void)platform::remove_directory(stage_root);
    const StageCleanup cleanup{stage_root};
    if (!copy_build_tree(src_root, stage_dir, error)) return false;
    // an update in place stays the project's build folder
    if (const std::string marker = platform::join(src_root, kOutMarker); !has_out && platform::exists(marker) && !platform::is_link(marker) && !platform::copy_file(marker, platform::join(stage_dir, kOutMarker))) {
        error = "cannot copy " + marker;
        return false;
    }
    const std::string stage_layout = layout_directory(stage_dir);
    if (stage_layout.empty() || !platform::exists(platform::join(stage_layout, "manifest.json"))) {
        error = "staged build at " + stage_dir + " has no manifest.json";
        return false;
    }

    std::uint64_t updated = 0, total_bytes = 0, changed_bytes = 0;
    for (const auto& [old_path, old_hash] : old_runtime_hashes) {
        if (staged_paths.contains(old_path)) continue;
        (void)platform::remove_file(listed_file_path(stage_layout, old_path));
        ++updated;
    }
    for (const StagedRuntime& sr : staged) {
        total_bytes += sr.bytes.size();
        const auto prev = old_runtime_hashes.find(sr.path);
        const std::string hex = sr.hash.hex();
        const bool same = prev != old_runtime_hashes.end() && prev->second == hex && !sr.code_signed;
        const std::string full = listed_file_path(stage_layout, sr.path);
        if (!same || !platform::exists(full)) {
            if (!platform::create_directories(std::string(platform::parent_path(full))) || !platform::write_file(full, sr.bytes)) {
                error = "cannot write " + full;
                return false;
            }
            if (sr.executable && !platform::set_executable(full)) { error = "cannot mark " + full + " executable"; return false; }
            if (prev == old_runtime_hashes.end() || prev->second != hex) {
                ++updated;
                changed_bytes += sr.bytes.size();
            }
        } else if (sr.executable && !platform::is_executable(full) && !platform::set_executable(full)) {
            error = "cannot mark " + full + " executable";
            return false;
        }
    }

    Array& list = files->as_array();
    std::erase_if(list, [&](const Value& f) { return detail::string_or_empty(f, "class") == "runtime" && !stays(detail::string_or_empty(f, "path")); });
    for (const StagedRuntime& sr : staged) {
        Object fo{{"path", Value(sr.path)}, {"class", Value("runtime")}, {"size", Value(static_cast<std::uint64_t>(sr.bytes.size()))}, {"hash", Value(sr.hash.hex())}};
        if (sr.executable) fo.emplace_back("program", Value(sr.engine_program.value_or(sr.hash).hex()));
        if (sr.code_signed) fo.emplace_back("signed", Value(true));
        list.emplace_back(std::move(fo));
    }
    std::sort(list.begin(), list.end(), [](const Value& x, const Value& y) { return detail::string_or_empty(x, "path") < detail::string_or_empty(y, "path"); });

    // the new runtime's software has the new runtime's notices
    constexpr std::string_view kNotices = "THIRD_PARTY_NOTICES.txt";
    std::vector<std::uint8_t> notices_before, notices_now;
    // an application's build has them beside it too; a file of another text is not the build's
    const auto renew_beside = [&](const std::string& folder) {
        const std::string beside = platform::join(folder, kNotices);
        std::vector<std::uint8_t> there;
        return notices_now.empty() || !platform::exists(beside) || !platform::read_file(beside, there) || there != notices_before || platform::write_file(beside, notices_now);
    };
    if (const auto entry = std::ranges::find_if(list, [&](const Value& f) { return detail::string_or_empty(f, "path") == kNotices; }); entry != list.end()) {
        const auto in_layout = [&](std::string_view pth) {
            if (pth.ends_with('/')) return std::ranges::any_of(staged_paths, [&](const std::string& path) { return path.starts_with(pth); });
            if (!game.empty() && pth == exporter->native_game_file()) pth = game;
            return std::ranges::any_of(list, [&](const Value& f) { return detail::string_or_empty(f, "path") == pth; });
        };
        std::vector<std::string> features;
        if (!game.empty() || has_assemblies || in_layout("dotnet/")) features.emplace_back("csharp");
        std::string notices;
        if (!detail::game_notices(rt_root, plat, exporter->host_notices(), features, in_layout, notices, error)) return false;
        const std::string file = platform::join(stage_layout, kNotices);
        if (!platform::read_file(file, notices_before)) return cannot_read(file, error);
        detail::keep_road_notices(notices_before, notices);
        const std::string_view before_text(reinterpret_cast<const char*>(notices_before.data()), notices_before.size());
        const std::string marker = "\n" + std::string(80, '=') + "\nData sources\n" + std::string(80, '=') + "\n";
        if (const std::size_t at = before_text.find(marker); at != std::string_view::npos && notices.find(marker) == std::string::npos) notices.append(before_text.substr(at));
        notices_now.assign(notices.begin(), notices.end());
        if (!platform::write_file(file, notices_now) || (bundle && !application_folder(src_root) && !renew_beside(stage_dir))) { error = "cannot write " + std::string(kNotices) + " into " + stage_dir; return false; }
        entry->set("size", Value(static_cast<std::uint64_t>(notices_now.size())));
        entry->set("hash", Value(core::sha256(notices_now).hex()));
    }

    report.before_build = detail::string_or_empty(*ident, "build");
    report.before_engine = before_engine;
    report.after_engine = after_engine;
    report.platform = plat;
    report.runtime_files = staged.size();
    report.updated_files = updated;
    report.runtime_bytes = total_bytes;
    report.changed_bytes = changed_bytes;

    if (player->find("module_patches") == nullptr) player->set("module_patches", Value(Array{}));
    ident->set("engine", Value(after_engine));
    ident->set("runtime", Value(class_hash(*files, "runtime")));
    ident->set("build", Value(""));
    m.set("framework", Value(framework));  // a member more moves the others, so `identity` is looked up again
    report.after_build = core::sha256(core::json::write(m)).hex();
    m.find("identity")->set("build", Value(report.after_build));
    const std::string manifest_text = core::json::write(m) + "\n";
    const std::string signature = key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(manifest_text.data()), manifest_text.size())) + "\n";
    if (!platform::write_text(platform::join(stage_layout, "manifest.json"), manifest_text) ||
        !platform::write_text(platform::join(stage_layout, "manifest.sig"), signature)) {
        error = "cannot write the manifest into " + stage_layout;
        return false;
    }
    for (const Exporter* x : exporters()) if (!x->rebased(stage_layout, report.after_build, seal_follows, report.warnings, error)) return false;

    if (!copy_symbols(symbols_store, player_symbols, symbols, report, error)) return false;

    std::string ren_err;
    if (has_out) {
        if (platform::exists(dst_root) && !platform::remove_empty_directory(dst_root)) {
            error = "cannot replace empty output folder " + dst_root;
            return false;
        }
        if (!platform::rename(stage_dir, dst_root, &ren_err)) {
            error = "cannot move staged build to " + dst_root + (ren_err.empty() ? std::string() : ": " + ren_err);
            return false;
        }
    } else {
        const std::string backup_dir = src_root + ".jage-rt-prev-" + tag;
        if (platform::exists(backup_dir)) (void)platform::remove_directory(backup_dir);
#if defined(_WIN32)
        build_lock.release();  // Windows renames no folder with an open file in it
#endif
        if (!platform::rename(src_root, backup_dir, &ren_err)) {
            error = "cannot stage in-place replacement of " + src_root + (ren_err.empty() ? std::string() : ": " + ren_err);
            return false;
        }
        if (!platform::rename(stage_dir, src_root, &ren_err)) {
            error = "cannot swap updated build into " + src_root + (ren_err.empty() ? std::string() : ": " + ren_err);
            if (std::string why; !platform::rename(backup_dir, src_root, &why)) error += "; the build as it was lies in " + backup_dir + ", which has to be renamed to " + src_root + " again" + (why.empty() ? std::string() : " (" + why + ")");
            return false;
        }
        if (application_folder(src_root) && !renew_beside(std::string(platform::parent_path(src_root)))) report.warnings.push_back("cannot write " + std::string(kNotices) + " beside " + src_root + ": it still names the software of the earlier runtime");
        if (!platform::remove_directory(backup_dir)) report.warnings.push_back("cannot remove " + backup_dir + ", the build before the update: remove it by hand");
    }
    for (const std::string& w : report.warnings) core::emit(core::Severity::Warning, "build", w);
    return true;
}

std::span<const Deriver> derivers() noexcept {
    static constexpr Deriver kDerivers[] = {
        {"mesh", assets::kMeshEncoderVersion},
        {"texture", assets::kTextureEncoderVersion},
        {"model_texture", assets::kModelTextureVersion},
        {"model_clip", animation::kClipEncoderVersion},
        {"audio", assets::kAudioEncoderVersion},
        {"impulse_response", assets::kImpulseResponseVersion},
        {"sprite_atlas", assets::kSpriteAtlasPackerVersion},
        {"impostor", assets::kImpostorTextureVersion},
        {"glyph_pages", assets::kFontEncoderVersion},
#if defined(JAGE_BUILD_TERRAIN)
        {"terrain_layers", static_cast<std::uint32_t>(terrain::kTerrainLayersFormat) << 16 | assets::kTextureEncoderVersion},
#endif
    };
    return kDerivers;
}

void set_pack_key_provider(PackKeyProvider p) {
    const std::lock_guard lock(provider_mutex());
    provider() = std::move(p);
}

namespace {
constexpr std::size_t kNoEnd = ~std::size_t{0};
constexpr std::size_t kContentListBeside = std::size_t{256} << 10;
std::size_t skip_space(std::string_view t, std::size_t i) noexcept {
    while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i;
    return i;
}
// The end of the JSON value at `i` by its strings and brackets alone; what is read from it is parsed in full.
std::size_t value_end(std::string_view t, std::size_t i) noexcept {
    std::size_t depth = 0;
    for (; i < t.size(); ++i) {
        const char c = t[i];
        if (c == '"') {
            for (++i; i < t.size() && t[i] != '"'; ++i) if (t[i] == '\\') ++i;
            if (i >= t.size()) return kNoEnd;
            if (depth == 0) return i + 1;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth == 0) return i;
            if (--depth == 0) return i + 1;
        } else if (depth == 0 && (c == ',' || c == ' ' || c == '\n' || c == '\r' || c == '\t')) {
            return i;
        }
    }
    return kNoEnd;
}
// The manifest's text with its two long lists cut out as they stand: `rest` parses in the time of a small file whatever the game holds.
bool cut_lists(std::string_view text, std::string& rest, std::string_view& content, std::string_view& assets) {
    std::size_t i = skip_space(text, 0), copied = 0;
    if (i >= text.size() || text[i] != '{') return false;
    for (++i;;) {
        i = skip_space(text, i);
        if (i >= text.size()) return false;
        if (text[i] == '}') break;
        if (text[i] == ',') { ++i; continue; }
        if (text[i] != '"') return false;
        const std::size_t key_end = value_end(text, i);
        if (key_end == kNoEnd) return false;
        const std::string_view key = text.substr(i + 1, key_end - i - 2);
        i = skip_space(text, key_end);
        if (i >= text.size() || text[i] != ':') return false;
        i = skip_space(text, i + 1);
        const std::size_t end = value_end(text, i);
        if (end == kNoEnd || end == i) return false;
        if ((key == "content" || key == "assets" || key == "derivations") && text[i] == '[') {
            if (key == "content") content = text.substr(i, end - i);
            else if (key == "assets") assets = text.substr(i, end - i);
            rest.append(text, copied, i - copied);
            rest += "[]";
            copied = end;
        }
        i = end;
    }
    rest.append(text, copied, std::string_view::npos);
    return true;
}
// A member of an object as the engine's writer puts it: no escape, no control character, a whole number in digits.
bool plain_text(std::string_view v, std::string_view& out) noexcept {
    if (v.size() < 2 || v.front() != '"') return false;
    out = v.substr(1, v.size() - 2);
    return std::none_of(out.begin(), out.end(), [](char c) { return c == '\\' || static_cast<unsigned char>(c) < 0x20; });
}
bool plain_number(std::string_view v, std::uint64_t& out) noexcept {
    const auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), out);
    return ec == std::errc() && p == v.data() + v.size() && out <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) && (v.size() == 1 || v.front() != '0');
}
}  // namespace

namespace {
std::atomic<std::uint64_t> g_manifest_texts_read{0};
// a text the cut does not follow is parsed whole for its message
bool parse_cut(std::string_view text, Value& head, std::string_view& content, std::string_view& assets, core::json::ParseError& error) {
    std::string rest;
    if (cut_lists(text, rest, content, assets)) return core::json::parse(rest, head, error);
    content = assets = {};
    return core::json::parse(text, head, error);
}
}  // namespace

bool parse_manifest_head(std::string_view text, Value& out, core::json::ParseError& error) {
    std::string_view content, assets;
    return parse_cut(text, out, content, assets, error);
}

void read_manifest_text(std::string_view path, ManifestText& out) {
    out = ManifestText();
    if (!platform::read_file(path, out.bytes)) { out.bytes.clear(); return; }
    g_manifest_texts_read.fetch_add(1, std::memory_order_relaxed);
    out.there = true;
    out.parsed = parse_cut(std::string_view(reinterpret_cast<const char*>(out.bytes.data()), out.bytes.size()), out.head, out.content, out.assets, out.error);
}

std::uint64_t manifest_texts_read() noexcept { return g_manifest_texts_read.load(std::memory_order_relaxed); }

namespace {
std::atomic<std::uint64_t> g_prefetched_bytes{0};
}  // namespace

JAGE_MEMORY_POOL("jage-prefetch", "build", "verified packages held for their first read", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return g_prefetched_bytes.load(std::memory_order_relaxed); });

// The mounted content: packs by index, opened at their first read, files by path, the directory tree and the asset index the database reads.
struct Content::Impl final : platform::MountedTree {
    struct File { std::string path; core::Sha256 hash; std::uint64_t size = 0; std::size_t pack = 0; };
    struct Slot { std::string file, name, table, texture_format; std::uint64_t size = 0; bool absent = false; };
    Value manifest;
    std::string dir;
    std::vector<Slot> slots;
    mutable std::vector<std::unique_ptr<Pack>> packs;  // each written once, under open_mutex, before its flag
    std::unique_ptr<std::atomic<bool>[]> pack_open;
    mutable std::mutex open_mutex;
    mutable std::mutex key_mutex;
    mutable std::map<std::string, PackKey> keys;
    std::vector<File> files;  // with dirs: read from content_text beside the start, behind await_files
    std::string content_text, files_error;
    mutable std::mutex files_mutex;
    mutable std::atomic<bool> files_ready{true};
    platform::ThreadHandle files_thread;
    bool files_beside = false;
    std::uint64_t files_accounted = 0;
    std::vector<Listed> listed;
    std::unique_ptr<std::atomic<bool>[]> listed_checked;
    std::map<std::string, std::vector<platform::FileInfo>> dirs;
    std::vector<std::uint8_t> index;
    std::map<std::string, std::vector<std::uint8_t>> code;  // verified bytes of the code and the C# runtime, by path
    bool defer = false, started = false;  // a game's start opens its packs at their reads and hashes code and data in finish_game
    std::vector<std::shared_ptr<VerifiedFolder>> folders;
    std::function<void(const std::string&)> on_failure;
    std::shared_ptr<Tally> tally = std::make_shared<Tally>();
    std::atomic<bool> stop{false};
    platform::ThreadHandle background;
    bool development = true;
    bool development_build = false;
    platform::FileLock verified_hold;
    std::string verified_hold_path;
    std::uint64_t accounted_bytes = 0;

    struct HeadBlock {
        std::map<std::uint32_t, std::vector<std::uint8_t>> parts;
        std::uint64_t bytes = 0;
        ~HeadBlock() { g_prefetched_bytes.fetch_sub(bytes, std::memory_order_relaxed); }
    };
    mutable detail::HeadCache<HeadBlock> heads;
    mutable std::mutex prefetch_mutex;
    mutable std::map<const File*, std::vector<std::uint8_t>> prefetched;
    mutable bool prefetch_started = false;
    mutable std::atomic<bool> prefetch_active{false};

    // a sprite page inflated ahead: 0 queued, 1 the thread reads it, 2 inflated, 3 taken, dropped or read by a read that came first
    struct Ahead {
        std::size_t pack = 0;
        const PackEntry* entry = nullptr;
        int state = 0;
        bool ok = false;
        std::vector<std::uint8_t> bytes;
    };
    std::vector<Ahead> ahead;  // of ahead_packs, by (pack, hash); filled before ahead_on, never resized after
    std::vector<std::size_t> ahead_packs;
    std::string ahead_table;  // the sprite table whose atlas pages the thread inflates
    bool is_ahead_pack(std::size_t i) const noexcept { return std::find(ahead_packs.begin(), ahead_packs.end(), i) != ahead_packs.end(); }
    platform::ThreadHandle ahead_thread;
    std::atomic<bool> ahead_on{false};
    bool ahead_ended = false;  // under ahead_mutex
    mutable std::mutex ahead_mutex;
    mutable std::condition_variable ahead_cv;
    mutable std::atomic<std::uint64_t> ahead_inflated{0}, ahead_failed{0}, ahead_bytes{0}, ahead_ns{0}, ahead_taken{0}, ahead_waited{0}, ahead_wait_ns{0}, ahead_dropped{0};
    mutable std::atomic<std::uint64_t> on_read{0}, on_read_ns{0};

    std::vector<StartRead> start_reads;  // checked at open
    std::uint64_t start_read_bytes = 0;
    std::size_t start_reads_skipped = 0;
    platform::ThreadHandle reading;
    std::mutex reading_mutex;
    std::condition_variable reading_cv;
    std::string reading_format;  // with the next two under reading_mutex
    bool reading_format_known = false;
    bool reading_ended = false;
    std::atomic<std::uint64_t> reading_bytes{0}, reading_ns{0};
    std::atomic<bool> reading_done{false};

    ~Impl() override;
    void sync_accounted_bytes() noexcept;
    void run_ahead();
    void run_read_ahead();
    [[nodiscard]] bool read_ahead_ended() { const std::lock_guard lock(reading_mutex); return reading_ended; }
    [[nodiscard]] bool read_ahead_pack(std::size_t pack, std::span<const StartRead> ranges, std::uint64_t& left);
    [[nodiscard]] bool take_ahead(std::size_t pack, const PackEntry& e, std::vector<std::uint8_t>& out) const;

    [[nodiscard]] bool verify_start(std::string& error);
    [[nodiscard]] bool verify_rest(std::int64_t pause_ns, std::string& error);
    void read_files();
    void await_files() const {
        if (files_ready.load(std::memory_order_acquire)) return;
        const std::lock_guard lock(files_mutex);
        if (!files_ready.load(std::memory_order_relaxed)) const_cast<Impl*>(this)->read_files();
    }
    [[nodiscard]] bool check_worlds(std::string& error) const;

    const File* find(std::string_view path) const {
        await_files();
        const auto it = std::lower_bound(files.begin(), files.end(), path, [](const File& f, std::string_view p) { return f.path < p; });
        return it != files.end() && it->path == path ? &*it : nullptr;
    }
    // a pack, mapped and its table checked against the manifest at its first use
    const Pack* pack_at(std::size_t i, std::string& error) const {
        if (pack_open[i].load(std::memory_order_acquire)) return packs[i].get();
        const std::lock_guard lock(open_mutex);
        if (pack_open[i].load(std::memory_order_relaxed)) return packs[i].get();
        const Slot& s = slots[i];
        auto pack = std::make_unique<Pack>();
        if (!pack->open(platform::join(dir, s.file), error)) return nullptr;
        if (pack->size() != s.size || pack->table_hash().hex() != s.table) { error = s.file + " does not match the manifest"; return nullptr; }
        if (pack->version() < 2) { error = s.file + " is a pack of version " + std::to_string(pack->version()) + " without chunk hashes, which this player refuses"; return nullptr; }
        tally->tables.fetch_add(pack->table_bytes(), std::memory_order_relaxed);
        packs[i] = std::move(pack);
        pack_open[i].store(true, std::memory_order_release);
        return packs[i].get();
    }
    // a pack's key: given, from the environment at open, else asked once of the game's provider; <pack>.<part> takes <pack>'s
    bool key_for(std::size_t pack, PackKey& out) const {
        const std::lock_guard lock(key_mutex);
        const std::string& name = slots[pack].name;
        const std::string owner(key_pack_name(name));
        if (const auto k = keys.find(name); k != keys.end()) { out = k->second; return true; }
        if (const auto k = keys.find(owner); k != keys.end()) { out = k->second; return true; }
        PackKeyProvider p;
        { const std::lock_guard plock(provider_mutex()); p = provider(); }
        if (!p || !p(owner, out)) return false;
        keys[owner] = out;
        return true;
    }
    bool read_entry(std::size_t i, const Pack& pack, const PackEntry& e, std::string_view what, std::vector<std::uint8_t>& out, std::string& error) const {
        // a deflated package of the pack inflated ahead: its job's bytes, else this read inflates it and counts that
        const bool deflated = e.compression == Compression::Deflate && ahead_on.load(std::memory_order_acquire) && is_ahead_pack(i);
        if (deflated && take_ahead(i, e, out)) return true;
        PackKey key{};
        const bool keyed = e.encrypted && key_for(i, key);
        const std::int64_t began = deflated ? platform::monotonic_ns() : 0;
        const bool read = pack.read(e, keyed ? &key : nullptr, out, error);
        if (deflated) {
            on_read.fetch_add(1, std::memory_order_relaxed);
            on_read_ns.fetch_add(static_cast<std::uint64_t>(platform::monotonic_ns() - began), std::memory_order_relaxed);
        }
        if (read) return true;
        error = slots[i].file + (error.starts_with("chunk ") ? " does not match the manifest: " : ": ") + error + ", read for " + std::string(what);
        return false;
    }
    bool read_range(std::string_view path, std::uint64_t offset, std::size_t count,
                    std::vector<std::uint8_t>& out, std::string& error) const override {
        const auto* f = find(path);
        const auto* pack = f ? pack_at(f->pack, error) : nullptr;
        const auto* entry = pack ? pack->find(f->hash) : nullptr;
        if (!entry) { error = "package missing for " + std::string(path); return false; }
        PackKey key{};
        const bool keyed = entry->encrypted && key_for(f->pack, key);
        if (pack->read_range(*entry, keyed ? &key : nullptr, offset, count, out, error)) return true;
        error = slots[f->pack].file + ": " + error + ", read for " + std::string(path);
        if (on_failure) on_failure(error);
        return false;
    }
    void read_heads(std::span<Head> paths) const override {
        using Block = std::pair<std::size_t, std::uint32_t>;
        std::map<Block, std::vector<Pack::HeadRead>> wanted;
        std::string error;
        for (auto& path : paths) {
            path.bytes.clear();
            const auto* f = find(path.path);
            if (!f) continue;
            const auto* pack = pack_at(f->pack, error);
            if (!pack) continue;
            const auto* body = pack->find(f->hash);
            if (const auto* head = body ? pack->head(*body) : nullptr)
                wanted[{f->pack, head->block}].push_back({head, &path.bytes});
        }
        for (auto& [block, requests] : wanted) {
            auto kept = heads.find(block);
            if (!kept) {
                const auto& pack = *packs[block.first];
                const auto& first = *requests.front().entry;
                PackKey key{};
                const bool keyed = first.encrypted && key_for(block.first, key);
                const auto range = pack.block(first);
                constexpr std::uint64_t limit = 8u << 20;
                auto read = std::make_shared<HeadBlock>();
                std::vector<Pack::HeadRead> all;
                std::uint64_t bytes = 0;
                for (const auto& entry : range.parts) {
                    if (entry.size > limit - bytes) { all.clear(); break; }
                    bytes += entry.size;
                    all.push_back({&entry, &read->parts[entry.head_index]});
                }
                // A failed neighbour cannot invalidate a sound part.
                if (all.empty() || !pack.read_heads(all, keyed ? &key : nullptr, error)) {
                    for (const auto& request : requests) if (!pack.read_heads({&request, 1}, keyed ? &key : nullptr, error)) {
                        if (on_failure) on_failure(error);
                        core::emit(core::Severity::Error, "build", error);
                    }
                    continue;
                }
                g_prefetched_bytes.fetch_add(bytes, std::memory_order_relaxed);
                read->bytes = bytes;
                kept = std::move(read);
                heads.keep(block, kept);
            }
            for (const auto& request : requests) *request.out = kept->parts.at(request.entry->head_index);
        }
    }
    bool read_file(const File& f, std::vector<std::uint8_t>& out, std::string& error) const {
        const Pack* pack = pack_at(f.pack, error);
        if (pack == nullptr) return false;
        const PackEntry* e = pack->find(f.hash);
        if (e == nullptr) { error = f.path + " is not in " + slots[f.pack].name; return false; }
        return read_entry(f.pack, *pack, *e, f.path, out, error);
    }
    void prefetch(std::span<const std::string> paths) const override {
        if (paths.empty() || paths.size() > kPrefetchLimit) return;
        std::uint64_t left = 16 * kMiB;
        std::vector<const File*> plan;
        for (const auto& path : paths) {
            const File* f = find(path);
            if (f == nullptr || f->size == 0 || std::find(plan.begin(), plan.end(), f) != plan.end()) continue;
            if (f->size > left) return;
            left -= f->size;
            plan.push_back(f);
        }
        {
            const std::lock_guard lock(prefetch_mutex);
            if (prefetch_started) return;
            prefetch_started = true;
            for (const File* f : plan) prefetched.try_emplace(f);
            prefetch_active.store(!prefetched.empty());
        }
        for (const File* f : plan) {
            if (stop.load()) break;
            std::string error;
            const Pack* pack = pack_at(f->pack, error);
            const PackEntry* entry = pack != nullptr ? pack->find(f->hash) : nullptr;
            std::vector<std::uint8_t> bytes;
            const bool ok = entry != nullptr && !entry->encrypted && entry->size == f->size && pack->read(*entry, nullptr, bytes, error);
            const std::lock_guard lock(prefetch_mutex);
            if (!ok) {
                prefetched.erase(f);
                if (prefetched.empty()) prefetch_active.store(false);
            } else if (auto it = prefetched.find(f); it != prefetched.end()) {
                g_prefetched_bytes.fetch_add(bytes.size(), std::memory_order_relaxed);
                it->second = std::move(bytes);
            }
        }
    }
    std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t limit, std::span<std::uint64_t> asked) const override;
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        if (relative == "cache/index.json") { out = index; return true; }
        const File* f = find(relative);
        std::string error;
        if (f == nullptr) return false;
        if (prefetch_active.load()) {
            const std::lock_guard lock(prefetch_mutex);
            // An early read cancels delivery and does its own check without waiting.
            auto copy = prefetched.extract(f);
            if (prefetched.empty()) prefetch_active.store(false);
            if (!copy.empty() && !copy.mapped().empty()) {
                g_prefetched_bytes.fetch_sub(copy.mapped().size(), std::memory_order_relaxed);
                out = std::move(copy.mapped());
                return true;
            }
        }
        if (!read_file(*f, out, error)) {
            if (on_failure) on_failure(error);
            core::emit(core::Severity::Error, "build", error);
            return false;
        }
        return true;
    }
    bool stat(std::string_view relative, platform::FileInfo& out) const override {
        out = platform::FileInfo{};
        if (relative == "cache/index.json") { out.size = index.size(); return true; }
        if (const File* f = find(relative)) { out.size = f->size; return true; }
        if (dirs.contains(std::string(relative))) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view relative, std::vector<platform::FileInfo>& out) const override {
        await_files();
        const auto it = dirs.find(std::string(relative));
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    }
};

namespace {
std::atomic<std::uint64_t> g_build_content_index_bytes{0};
}  // namespace

Content::Impl::~Impl() {
    for (const auto& item : prefetched) g_prefetched_bytes.fetch_sub(item.second.size(), std::memory_order_relaxed);
    if (files_thread.joinable) platform::join_thread(files_thread);
    if (accounted_bytes + files_accounted != 0) g_build_content_index_bytes.fetch_sub(accounted_bytes + files_accounted, std::memory_order_relaxed);
}

// One entry of the content list without a value tree; false leaves it to the parser, which also words what is wrong with one.
static bool read_content_entry(std::string_view t, std::string& path, core::Sha256& hash, std::uint64_t& size, std::uint64_t& pack) {
    if (t.size() < 2 || t.front() != '{' || t.back() != '}') return false;
    unsigned seen = 0;
    for (std::size_t i = skip_space(t, 1);;) {
        if (i >= t.size() || t[i] != '"') return false;
        const std::size_t key_end = value_end(t, i);
        if (key_end == kNoEnd) return false;
        const std::string_view key = t.substr(i + 1, key_end - i - 2);
        i = skip_space(t, key_end);
        if (i >= t.size() || t[i] != ':') return false;
        i = skip_space(t, i + 1);
        const std::size_t end = value_end(t, i);
        if (end == kNoEnd || end == i) return false;
        const std::string_view v = t.substr(i, end - i);
        std::string_view text;
        const unsigned bit = key == "path" ? 1u : key == "hash" ? 2u : key == "size" ? 4u : key == "pack" ? 8u : 0u;
        if ((seen & bit) != 0) return false;
        if (bit == 1 && plain_text(v, text)) path.assign(text);
        else if (bit == 2 && plain_text(v, text) && parse_hex_hash(text, hash)) {}
        else if (bit == 4 && plain_number(v, size)) {}
        else if (bit == 8 && plain_number(v, pack)) {}
        else return false;
        seen |= bit;
        i = skip_space(t, end);
        if (i + 1 == t.size()) return seen == 15;
        if (i >= t.size() || t[i] != ',') return false;
        i = skip_space(t, i + 1);
    }
}

// The manifest's content list into the files by path and the directory tree; under files_mutex, once.
void Content::Impl::read_files() {
    std::string error;
    std::vector<File> read;
    const std::string_view text = content_text;
    std::size_t i = skip_space(text, 1), n = 0;
    if (text.size() < 2 || text.front() != '[' || text.back() != ']') error = "manifest.json content is no list";
    while (error.empty() && i + 1 < text.size()) {
        const std::size_t end = value_end(text, i);
        const std::string where = "manifest.json content " + std::to_string(n++);
        if (end == kNoEnd || end == i) { error = where + " does not read"; break; }
        const std::string_view entry = text.substr(i, end - i);
        File file;
        std::uint64_t pack = 0;
        if (!read_content_entry(entry, file.path, file.hash, file.size, pack)) {
            Value f;
            core::json::ParseError perr;
            std::string hash;
            std::int64_t named = 0;
            if (!core::json::parse(entry, f, perr)) { error = where + ": " + perr.message; break; }
            if (!detail::object_at(f, where, error) || !detail::string_member(f, "path", where, file.path, error) || !detail::string_member(f, "hash", where, hash, error) || !detail::size_member(f, "size", where, file.size, error) || !detail::int_member(f, "pack", where, named, error)) break;
            if (!parse_hex_hash(hash, file.hash)) { error = "manifest.json lists " + file.path + " badly"; break; }
            pack = named < 0 ? slots.size() : static_cast<std::uint64_t>(named);
        }
        if (pack >= slots.size()) { error = file.path + " names no pack of the manifest"; break; }
        file.pack = static_cast<std::size_t>(pack);
        read.push_back(std::move(file));
        i = skip_space(text, end);
        if (i + 1 == text.size()) break;
        if (i >= text.size() || text[i] != ',') { error = "manifest.json content does not read after its entry " + std::to_string(n - 1); break; }
        i = skip_space(text, i + 1);
        if (i + 1 == text.size()) error = "manifest.json content ends in a comma";
    }
    if (error.empty()) {
        std::sort(read.begin(), read.end(), [](const File& a, const File& b) { return a.path < b.path; });
        files = std::move(read);
        for (const File& f : files) add_to_tree(dirs, f.path, f.size);
    }
    add_to_tree(dirs, "cache/index.json", index.size());
    add_to_tree(dirs, "assets", 0, true);  // the asset database opens over a project without assets too
    sort_tree(dirs);
    std::string().swap(content_text);
    files_accounted = static_cast<std::uint64_t>(files.capacity()) * sizeof(File);
    g_build_content_index_bytes.fetch_add(files_accounted, std::memory_order_relaxed);
    files_error = std::move(error);
    if (!files_error.empty() && files_beside) core::emit(core::Severity::Error, "build", files_error);
    files_ready.store(true, std::memory_order_release);
}

void Content::Impl::sync_accounted_bytes() noexcept {
    std::uint64_t total = static_cast<std::uint64_t>(index.capacity()) + static_cast<std::uint64_t>(listed.capacity()) * sizeof(Listed);
    for (const auto& [path, bytes] : code) total += static_cast<std::uint64_t>(bytes.capacity());
    if (total != accounted_bytes) {
        if (total > accounted_bytes) g_build_content_index_bytes.fetch_add(total - accounted_bytes, std::memory_order_relaxed);
        else g_build_content_index_bytes.fetch_sub(accounted_bytes - total, std::memory_order_relaxed);
        accounted_bytes = total;
    }
}

JAGE_MEMORY_POOL("build-content-index", "build", "mounted build content index and verified start code buffers", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return g_build_content_index_bytes.load(std::memory_order_relaxed); });

namespace {
std::mutex g_inflate_ahead_hook_mutex;
std::function<void(const core::Sha256&)> g_inflate_ahead_hook;
std::function<void(const StartRead&)> g_read_ahead_hook;  // under the same mutex
std::uint64_t g_read_ahead_limit = kReadAheadBytes;
std::atomic<std::uint64_t> g_inflate_ahead_held{0};
}  // namespace

Content::Content() : impl_(std::make_shared<Impl>()) {}
Content::~Content() {
    impl_->stop.store(true);
    {
        // the thread skips what it has not read yet and drops what it reads now
        const std::lock_guard lock(impl_->ahead_mutex);
        impl_->ahead_ended = true;
        for (Impl::Ahead& a : impl_->ahead) {
            g_inflate_ahead_held.fetch_sub(a.bytes.size(), std::memory_order_relaxed);
            a.bytes = {};
        }
    }
    end_read_ahead();
    if (impl_->reading.joinable) platform::join_thread(impl_->reading);
    if (impl_->ahead_thread.joinable) platform::join_thread(impl_->ahead_thread);
    if (impl_->background.joinable) platform::join_thread(impl_->background);
    if (!mounted_.empty()) {
        platform::unmount(mounted_);
        assets::forget_pack_fp_config(mounted_);
    }
    for (const auto& f : impl_->folders) platform::unmount(f->root);
    impl_->verified_hold.release();
    if (!impl_->verified_hold_path.empty()) (void)platform::remove_file(impl_->verified_hold_path);
}

// The files the game opens past every check (code, csharp/, dotnet/) hashed; code and the C# runtime kept as verified bytes.
bool Content::Impl::verify_start(std::string& error) {
    for (std::size_t i = 0; i < listed.size(); ++i) {
        const Listed& l = listed[i];
        if (other_installed_abi(dir, l.path)) {
            listed_checked[i].store(true);
            continue;
        }
        if (l.code_signed) {
            if (!platform::exists(listed_file_path(dir, l.path))) { error = l.path + " is missing"; return false; }
            listed_checked[i].store(true);
            // signed code the system checks as it loads: an installed package's from its place, other code from a copy as it is
            if (l.cls == "code" && in_installed_package(dir, l.path)) code[l.path] = {};
            else if (l.cls == "code" && !platform::read_file(listed_file_path(dir, l.path), code[l.path])) { error = l.path + " does not read"; return false; }
            continue;
        }
        if (l.check != Check::Start) continue;
        platform::MappedFile m;
        std::vector<std::uint8_t> got;
        // an installed package's library is hashed where the linker maps it from; its bytes are not copied
        const bool in_package = in_installed_package(dir, l.path);
        if (l.size != 0) {
            if (!open_listed(m, dir, l.path)) { error = l.path + " is missing"; return false; }
            if (!in_package) got.assign(m.bytes().begin(), m.bytes().end());
        }
        const std::span<const std::uint8_t> bytes = in_package ? m.bytes() : std::span<const std::uint8_t>(got);
        if (bytes.size() != l.size || !(core::sha256(bytes) == l.hash)) { error = l.path + " does not match the manifest"; return false; }
        m.unload();
        tally->code.fetch_add(l.size, std::memory_order_relaxed);
        listed_checked[i].store(true);
        if (l.cls == "code" || l.path.starts_with("csharp/")) code[l.path] = std::move(got);
    }
    // every pack opens; in a TCF-split install only the delivered texture format's packs are present while others are absent
    std::map<std::string, std::pair<std::size_t, std::size_t>> tex_counts;
    for (const Slot& s : slots) {
        if (s.texture_format.empty()) continue;
        auto& ct = tex_counts[s.texture_format];
        ++ct.second;
        if (platform::exists(platform::join(dir, s.file))) ++ct.first;
    }
    bool any_full_tex = false;
    for (const auto& [fmt, ct] : tex_counts)
        if (ct.second > 0 && ct.first == ct.second) any_full_tex = true;
    if (any_full_tex)
        for (const auto& [fmt, ct] : tex_counts)
            if (ct.first == 0) core::emit(core::Severity::Info, "build", "this install has no " + fmt + " texture packs: the player takes the texture format it has");
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].texture_format.empty() && any_full_tex && tex_counts[slots[i].texture_format].first == 0) {
            slots[i].absent = true;
            if (tally->pack_files >= slots[i].size) tally->pack_files -= slots[i].size;
            continue;
        }
        if (pack_at(i, error) == nullptr) return false;
    }
    started = true;
    sync_accounted_bytes();
    return true;
}

// Every chunk package a world index of the manifest names, looked up by path in the content table: O(chunks log n).
bool Content::Impl::check_worlds(std::string& error) const {
    const Value* worlds = manifest.find("worlds");
    if (worlds == nullptr) return true;
    if (worlds->type() != Type::Array) { error = "manifest.json worlds is not a list"; return false; }
    for (std::size_t i = 0; i < worlds->as_array().size(); ++i) {
        const Value& w = worlds->as_array()[i];
        const std::string where = "manifest.json world " + std::to_string(i);
        std::string name, index_path;
        if (!detail::object_at(w, where, error) || !detail::string_member(w, "name", where, name, error) || !detail::string_member(w, "index", where, index_path, error)) return false;
        const std::string target = detail::string_or_empty(w, "target");
        if (target.empty()) continue;
        const bool server = target == streaming::target_name(streaming::PackageTarget::Server);
        if (!server && target != streaming::target_name(streaming::PackageTarget::Client)) { error = "world " + name + ": unknown package target " + target; return false; }
        const streaming::PackageTarget kind = server ? streaming::PackageTarget::Server : streaming::PackageTarget::Client;
        const File* f = find(index_path);
        if (f == nullptr) { error = "world " + name + ": its index " + index_path + " is not in the build's content table"; return false; }
        std::vector<std::uint8_t> bytes;
        if (!read_file(*f, bytes, error)) return false;
        streaming::WorldIndex world;
        if (!streaming::WorldIndex::parse(bytes, world, error)) { error = "world " + name + ": " + error; return false; }
        if (!world.has_target(kind)) { error = "world " + name + ": its index names no " + target + " packages"; return false; }
        // a client index may name far-field proxy packages as well: each one in the table, by the same rule
        for (const streaming::PackageTarget each : {kind, streaming::PackageTarget::Proxy}) {
            if (each == streaming::PackageTarget::Proxy && (server || !world.has_target(each))) continue;
            const std::string folder(streaming::target_name(each));
            for (std::uint32_t c = 0; c < world.unit_count(); ++c) {
                const streaming::PackageEntry* p = world.package(each, c);
                if (p == nullptr || !p->present()) continue;
                const std::string key = world.unit_name(c);
                const std::string path = "streaming/" + name + "/" + folder + "/" + key + ".jagechunk";
                const File* pf = find(path);
                if (pf == nullptr) { error = "world " + name + " chunk " + key + ": its " + folder + " package " + path + " is not in the build's content table"; return false; }
                if (std::memcmp(pf->hash.bytes.data(), p->sha256, 32) != 0) { error = "world " + name + " chunk " + key + ": the content table's " + path + " is not the package the world index names"; return false; }
            }
        }
    }
    return true;
}

// The packs' chunks and the files no read reached, paced; a stop leaves the rest unchecked and is no mismatch.
bool Content::Impl::verify_rest(std::int64_t pause_ns, std::string& error) {
    await_files();
    if (!files_error.empty()) { error = files_error; return false; }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].absent) continue;
        const Pack* pack = pack_at(i, error);
        if (pack == nullptr) return false;
        for (std::size_t c = 0; c < pack->chunk_count(); ++c) {
            if (stop.load(std::memory_order_relaxed)) return true;
            if (pack->chunk_verified(c)) continue;
            std::uint64_t hashed = 0;
            if (!pack->verify_chunk(c, hashed, error)) { error = slots[i].file + " does not match the manifest: " + error; return false; }
            if (hashed == 0) continue;
            tally->background_chunks.fetch_add(1, std::memory_order_relaxed);
            tally->background_bytes.fetch_add(hashed, std::memory_order_relaxed);
            if (pause_ns > 0) platform::sleep_ns(pause_ns);
        }
    }
    for (std::size_t i = 0; i < listed.size(); ++i) {
        const Listed& l = listed[i];
        if (l.code_signed || listed_checked[i].load() || other_installed_abi(dir, l.path)) continue;
        if (!hash_paced(dir, l, pause_ns, &stop, error)) return false;
        if (stop.load(std::memory_order_relaxed)) return true;
        if (!listed_checked[i].exchange(true)) {
            tally->background_files.fetch_add(1, std::memory_order_relaxed);
            tally->background_bytes.fetch_add(l.size, std::memory_order_relaxed);
        }
    }
    tally->background_done.store(true);
    return true;
}

bool Content::open(std::string_view build, std::string_view public_key, std::string& error, ManifestText* read) {
    Impl& c = *impl_;
    std::string signature;
    c.dir = layout_directory(build);
    const std::string& dir = c.dir;
    ManifestText text;
    if (read != nullptr && read->there) text = std::exchange(*read, ManifestText());
    else read_manifest_text(platform::join(dir, "manifest.json"), text);
    if (!text.there || !platform::read_text(platform::join(dir, "manifest.sig"), signature)) { error = "no manifest.json and manifest.sig in " + dir; return false; }
    while (!signature.empty() && (signature.back() == '\n' || signature.back() == '\r')) signature.pop_back();
    if (!verify_signature(public_key, text.bytes, signature)) { error = "the build's manifest does not verify against the trusted key: the files are damaged or were changed"; return false; }
    c.tally->manifest = text.bytes.size();
    if (!text.parsed) { error = "manifest.json: " + text.error.message; return false; }
    c.manifest = std::move(text.head);
    const std::string_view content_list = text.content, asset_list = text.assets.empty() ? std::string_view("[]") : text.assets;
    const Value* version = c.manifest.find("version");
    const std::int64_t v = version != nullptr && version->is_number() ? version->as_int() : 0;
    if (v != kManifestVersion) {
        error = "manifest.json is version " + std::to_string(v) + (v < kManifestVersion ? ", whose packs carry no chunk hashes" : ", made by a newer engine") + ": this player (engine " +
                std::string(core::version_string()) + ") starts version " + std::to_string(kManifestVersion) + "; build the game again with engine " + std::string(core::version_string()) + (v < kManifestVersion ? " or newer" : "");
        return false;
    }
    const Value* packs = c.manifest.find("packs");
    const Value* content = c.manifest.find("content");
    const Value* files = c.manifest.find("files");
    const Value* id = c.manifest.find("identity");
    if (packs == nullptr || content == nullptr || files == nullptr || id == nullptr || files->type() != Type::Array || packs->type() != Type::Array || content->type() != Type::Array || id->type() != Type::Object) { error = "manifest.json lacks identity, packs, content or files"; return false; }
    if (const Value* s = c.manifest.find("signing")) c.development = s->as_string() != "release";
    if (const Value* d = c.manifest.find("development")) c.development_build = d->type() == Type::Bool && d->as_bool();
    if (!parse_listed(c.manifest, dir, c.listed, error)) return false;
    c.listed_checked = std::make_unique<std::atomic<bool>[]>(c.listed.size());
    for (const char* cls : {"runtime", "code", "content"})
        if (const Value* h = id->find(cls); h == nullptr || h->as_string() != class_hash(*files, cls)) { error = std::string("the manifest's ") + cls + " identity does not match its files"; return false; }
    for (std::size_t i = 0; i < packs->as_array().size(); ++i) {
        const Value& p = packs->as_array()[i];
        const std::string where = "manifest.json pack " + std::to_string(i);
        Impl::Slot slot;
        if (!detail::object_at(p, where, error) || !detail::string_member(p, "file", where, slot.file, error) || !detail::size_member(p, "size", where, slot.size, error) || !detail::string_member(p, "table", where, slot.table, error) || !detail::string_member(p, "name", where, slot.name, error)) return false;
        if (!detail::inside_build(slot.file)) { error = "manifest.json lists " + slot.file + " badly"; return false; }
        slot.texture_format = detail::string_or_empty(p, "texture_format");
        c.tally->pack_files += slot.size;
        c.slots.push_back(std::move(slot));
    }
    c.packs.resize(c.slots.size());
    c.pack_open = std::make_unique<std::atomic<bool>[]>(c.slots.size());
    std::vector<std::uint64_t> pack_sizes;
    for (const Impl::Slot& slot : c.slots) pack_sizes.push_back(slot.size);
    c.start_reads = detail::read_start_reads(c.manifest.find("start_reads"), pack_sizes, c.start_reads_skipped);
    c.start_read_bytes = 0;
    for (const StartRead& r : c.start_reads) c.start_read_bytes += r.size;
    if (c.start_reads_skipped != 0) core::emit(core::Severity::Warning, "build", "manifest.json lists " + std::to_string(c.start_reads_skipped) + " start_reads entries badly: the start reads those bytes when it needs them");
    c.index.assign({'{', '"', 'r', 'e', 'c', 'o', 'r', 'd', 's', '"', ':'});
    c.index.insert(c.index.end(), asset_list.begin(), asset_list.end());
    c.index.push_back('}');
    // the file list is as long as the game is large: a long one is read beside the start, and the first read by path waits for it
    c.content_text.assign(content_list.empty() ? std::string_view("[]") : content_list);
    c.files_ready.store(false, std::memory_order_release);
    const auto read_beside = [](void* p) {
        platform::set_current_thread_name("jage-content");
        static_cast<Impl*>(p)->await_files();
    };
    c.files_beside = c.content_text.size() >= kContentListBeside;
    if (!c.files_beside || !platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, read_beside, impl_.get(), c.files_thread)) {
        c.files_beside = false;
        c.await_files();
        if (!c.files_error.empty()) { error = c.files_error; return false; }
    }
    // keys of encrypted packs: JAGE_PACK_KEY_<NAME>, set_key, else the game's provider on first use
    std::set<std::string, std::less<>> key_names;
    for (const Impl::Slot& slot : c.slots) {
        std::string hex;
        PackKey key{};
        const platform::WipeOnExit wipe_hex(hex), wipe_key(key.data(), key.size());
        const std::string owner(key_pack_name(slot.name));
        if (!key_names.insert(owner).second) continue;
        if (platform::get_env(env_key_name(owner), hex) && parse_key(hex, key)) c.keys[owner] = key;
    }
    c.sync_accounted_bytes();
    return c.defer || c.verify_start(error);
}

bool Content::open_game(std::string_view exe_dir, std::string_view trusted_key, std::string_view state_dir, GameSetup& out, std::string& error) {
    return begin_game(exe_dir, trusted_key, state_dir, out, error) && finish_game(out, error);
}

std::string GameSetup::code_id() const {
    const bool hash = code.size() == 64 && std::all_of(code.begin(), code.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    return hash ? code : std::string();
}

bool Content::begin_game(std::string_view exe_dir, std::string_view trusted_key, std::string_view state_dir, GameSetup& out, std::string& error, ManifestText* read) {
    const std::string exe = layout_directory(exe_dir);
    impl_->defer = true;
    Value pj;
    if (!read_json(platform::join(exe, "player.json"), pj, error)) return false;
    if (pj.type() != Type::Object) { error = "player.json is not an object"; return false; }
    for (const auto& [k, v] : pj.as_object())
        if (k != "manifest" && k != "manifest_key") { error = "player.json of a built game names only its manifest; it names " + k; return false; }
    const Value* manifest = pj.find("manifest");
    if (manifest == nullptr || manifest->as_string() != "manifest.json") { error = "player.json names no manifest.json beside the player"; return false; }
    if (const Value* k = pj.find("manifest_key"); k != nullptr && k->as_string() != trusted_key) { error = "player.json names a key this player does not trust"; return false; }
    if (!open(exe, trusted_key, error, read)) return false;
    Impl& c = *impl_;
    const Value& id = *c.manifest.find("identity");
    if (id.find("build") == nullptr) { error = "manifest.json identity has no string member 'build'"; return false; }
    // rollback: a build older than the last one this install ran is refused
    const std::int64_t sequence = id.find("sequence") != nullptr ? id.find("sequence")->as_int() : 0;
    const std::string state = platform::join(std::string(state_dir), core::sha256(exe).hex().substr(0, 16) + ".json");
    Value last;
    std::string ignored;
    if (read_json(state, last, ignored) && last.find("sequence") != nullptr && last.find("sequence")->as_int() > sequence) {
        error = "this install ran release " + std::to_string(last.find("sequence")->as_int()) + "; the build's release " + std::to_string(sequence) + " is older";
        return false;
    }
    const std::string state_text = core::json::write(Value(Object{{"sequence", Value(sequence)}, {"build", Value(id.find("build")->as_string())}})) + "\n";
    if (std::string there; !platform::read_text(state, there) || there != state_text) {
        (void)platform::create_directories(std::string(state_dir));
        (void)platform::write_text(state, state_text);
    }
    const Value* player = c.manifest.find("player");
    if (player == nullptr || player->type() != Type::Object || player->find("project") == nullptr) { error = "the manifest names no player setup"; return false; }
    out = GameSetup{};
    out.build = id.find("build")->as_string();
    if (const Value* content = id.find("content"); content != nullptr && content->type() == Type::String) out.content = content->as_string();
    out.project = platform::normalize(platform::join(exe, player->find("project")->as_string()));
    out.profile = player->find("profile") != nullptr ? player->find("profile")->as_string() : std::string("desktop");
    out.family = player->find("family") != nullptr ? player->find("family")->as_string() : std::string("desktop");
    if (const Value* role = player->find("role"); role != nullptr && role->type() == Type::String) out.server = role->as_string() == "server";
    if (const Value* steam_id = player->find("steam_app_id"); steam_id != nullptr && steam_id->type() != Type::Null) {
        if (steam_id->type() != Type::Int || steam_id->as_int() <= 0 || steam_id->as_int() > 0xFFFFFFFFll) { error = "the manifest's player.steam_app_id is invalid"; return false; }
        out.steam_app_id = static_cast<std::uint32_t>(steam_id->as_int());
    }
    if (const Value* st = player->find("stencil"); st != nullptr && st->type() == Type::Bool) out.stencil = st->as_bool();
    if (const Value* sg = player->find("start_gate"); sg != nullptr && sg->type() == Type::Bool) out.start_gate = sg->as_bool();
    out.packages.clear();
    if (const Value* listed = player->find("packages"); listed != nullptr && listed->type() == Type::Array)
        for (const Value& x : listed->as_array()) {
            const std::string name = detail::string_or_empty(x, "name"), version = detail::string_or_empty(x, "version"), prefix = detail::string_or_empty(x, "prefix");
            if (!assets::plain_package_text(name) || !assets::plain_package_text(prefix) || version.empty() || version.find_first_of(" \n") != std::string::npos) { error = "the manifest's player.packages holds an entry that is no package"; return false; }
            out.packages += name + " " + version + " " + prefix + "\n";
        }
    if (const Value* fl = player->find("flipped_materials"); fl != nullptr && fl->type() == Type::Array) {
        for (const Value& item : fl->as_array()) if (item.type() == Type::String && !item.as_string().empty()) out.flipped_materials.push_back(item.as_string());
    }
    out.development = c.development_build;
    // Each top-level mount checks reads against the manifest.
    std::map<std::string, std::shared_ptr<VerifiedFolder>> trees;
    for (std::size_t i = 0; i < c.listed.size(); ++i) {
        const Listed& l = c.listed[i];
        if (l.check != Check::Read) continue;
        const std::size_t slash = l.path.find('/');
        const std::string top = l.path.substr(0, slash);
        if (platform::normalize(platform::join(exe, top)) == out.project) continue;  // the content mount's place: the background check reaches it
        std::shared_ptr<VerifiedFolder>& tree = trees[top];
        if (tree == nullptr) {
            tree = std::make_shared<VerifiedFolder>();
            tree->root = platform::join(exe, top);
            tree->on_failure = &c.on_failure;
            tree->tally = c.tally;
        }
        const std::string rel = slash == std::string::npos ? std::string() : l.path.substr(slash + 1);
        tree->files[rel] = VerifiedFolder::Entry{l.hash, l.size, &c.listed_checked[i]};
        if (!rel.empty()) add_to_tree(tree->dirs, rel, l.size);
    }
    for (auto& [top, tree] : trees) {
        sort_tree(tree->dirs);
        platform::mount(tree->root, tree);
        c.folders.push_back(std::move(tree));
    }
    return true;
}

bool Content::finish_game(GameSetup& out, std::string& error) {
    Impl& c = *impl_;
    if (!c.started && !c.verify_start(error)) return false;
    if (!c.check_worlds(error)) return false;
    const Value* player = c.manifest.find("player");
    // a game library shipped as a binary diff against the base library rebuilds here, checked against its hash
    if (const Value* gp = player->find("game_patch"); gp != nullptr && !gp->as_string().empty()) {
        if (installed_package_layout(c.dir)) { error = "an installed package loads its libraries from the package, which a binary game patch cannot change: the store replaces the whole package"; return false; }
        const Value* g = player->find("game");
        const Value* gh = player->find("game_hash");
        if (g == nullptr || gh == nullptr || !c.code.contains(g->as_string()) || !c.code.contains(gp->as_string())) { error = "the manifest's game patch names no code of the manifest"; return false; }
        std::vector<std::uint8_t> rebuilt;
        if (!binary_patch(c.code[g->as_string()], c.code[gp->as_string()], rebuilt, error) || core::sha256(rebuilt).hex() != gh->as_string()) {
            error = "the game library does not rebuild from " + gp->as_string() + (error.empty() ? std::string() : ": " + error);
            return false;
        }
        c.code[g->as_string()] = std::move(rebuilt);
        c.code.erase(gp->as_string());
    }
    if (const Value* mp = player->find("module_patches"); mp != nullptr && !mp->is_null()) {
        if (mp->type() != Type::Array) { error = "the manifest's module_patches is not an array"; return false; }
        if (!mp->as_array().empty() && installed_package_layout(c.dir)) { error = "an installed package loads its libraries from the package, which a binary module patch cannot change: the store replaces the whole package"; return false; }
        for (const Value& entry : mp->as_array()) {
            if (entry.type() != Type::Object) { error = "the manifest's module_patches entry is not an object"; return false; }
            const Value* mod = entry.find("module");
            const Value* pat = entry.find("patch");
            const Value* hash = entry.find("hash");
            if (mod == nullptr || mod->type() != Type::String || pat == nullptr || pat->type() != Type::String || hash == nullptr || hash->type() != Type::String ||
                mod->as_string().empty() || pat->as_string().empty() || hash->as_string().empty()) {
                error = "the manifest's module patch lacks module, patch or hash";
                return false;
            }
            if (!c.code.contains(mod->as_string()) || !c.code.contains(pat->as_string())) { error = "the manifest's module patch names no code of the manifest"; return false; }
            std::vector<std::uint8_t> rebuilt;
            if (!binary_patch(c.code[mod->as_string()], c.code[pat->as_string()], rebuilt, error) || core::sha256(rebuilt).hex() != hash->as_string()) {
                error = "the module " + mod->as_string() + " does not rebuild from " + pat->as_string() + (error.empty() ? std::string() : ": " + error);
                return false;
            }
            c.code[mod->as_string()] = std::move(rebuilt);
            c.code.erase(pat->as_string());
        }
    }
    // code loads from a private copy written from the verified bytes, so nothing swapped in after the check runs;
    // an installed package's libraries load from the package by file name, which the app cannot write
    const std::string verified_root = platform::join(platform::engine_cache_directory(), "verified");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Verified, verified_root);
    const std::string build_prefix = out.build.substr(0, 16);
    const std::string verified = platform::join(verified_root, build_prefix);
    const auto in_package = [&](std::string_view path) { return in_installed_package(c.dir, path); };
    // the project's native libraries load in place beside the player, where a P/Invoke of the game library looks (manual 28, "Native libraries")
    std::set<std::string> in_place;
    if (const Value* n = player->find("native_libraries"); n != nullptr && n->type() == Type::Array)
        for (const Value& v : n->as_array()) {
            if (v.type() != Type::String || !c.code.contains(v.as_string())) { error = "the manifest's native libraries name no code of the manifest"; return false; }
            in_place.insert(v.as_string());
        }
    // each verified library opened once by its full path and held: a later open by its name finds this image, never a search
    static std::vector<platform::Library>* held = new std::vector<platform::Library>();
    for (const std::string& path : in_place) {
        platform::Library lib;
        std::string why;
        // the path's canonical text: the loaders match a loaded image by that text before its file
        const std::string full = platform::canonical_path(listed_file_path(c.dir, path));
        if (full.empty() || !lib.open(full, why)) { error = "cannot load the native library " + path + ": " + (full.empty() ? std::string("no such file") : why); return false; }
        held->push_back(std::move(lib));
    }
    for (const auto& [path, bytes] : c.code) {
        if (in_package(path) || in_place.contains(path)) continue;
        const std::string to = platform::join(verified, path);
        // an equal copy stays: another instance of the game may have it loaded
        std::vector<std::uint8_t> there;
        if (platform::read_file(to, there) && there == bytes) continue;
        if (!platform::create_directories(std::string(platform::parent_path(to))) || !platform::write_file(to, bytes)) { error = "cannot write the verified copy " + to; return false; }
    }
    // Record origin manifest, hold a live lock for this Content, and prune aged dead unlocked siblings.
    if (platform::is_directory(verified)) {
        const std::string origin_file = platform::join(verified, ".origin");
        const std::string manifest_path = platform::join(c.dir, "manifest.json");
        const std::string canonical = platform::canonical_path(manifest_path);
        const std::string origin_text = (!canonical.empty() ? canonical : platform::normalize(manifest_path)) + "\n";
        if (std::string existing_origin; !platform::read_text(origin_file, existing_origin) || existing_origin != origin_text) {
            (void)platform::write_text(origin_file, origin_text);
        } else {
            (void)platform::touch_modified_time(origin_file);
        }
        static std::atomic<std::uint64_t> hold_seq{0};
        if (!c.verified_hold.held()) {
            const std::uint64_t seq = hold_seq.fetch_add(1, std::memory_order_relaxed) + 1;
            const std::string hold_path = platform::join(verified, ".hold-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(seq) + ".lock");
            if (c.verified_hold.acquire(hold_path)) c.verified_hold_path = hold_path;
        }
        (void)prune_dead_verified_copies(verified_root, build_prefix, 3600);
    }
    auto code_path = [&](const Value& v, std::string& path) {
        if (!c.code.contains(v.as_string())) { error = v.as_string() + " is not game code of the manifest"; return false; }
        path = in_package(v.as_string()) ? package_load_path(c.dir, v.as_string()) : platform::join(verified, v.as_string());
        return true;
    };
    for (const char* list : {"assemblies", "modules"})
        if (const Value* l = player->find(list); l != nullptr && l->type() == Type::Array)
            for (const Value& v : l->as_array()) {
                if (other_installed_abi(c.dir, v.as_string())) continue;
                std::string path;
                if (!code_path(v, path)) return false;
                (std::string_view(list) == "assemblies" ? out.assemblies : out.modules).push_back(path);
            }
    if (const Value* games = player->find("games"); games != nullptr && games->type() == Type::Object && !games->as_object().empty()) {
        const Value* picked = installed_package_layout(c.dir) ? games->find(android::kAbi) : &games->as_object().front().second;
        if (picked == nullptr || picked->as_string().empty()) { error = "the manifest has no game library for ABI " + std::string(android::kAbi); return false; }
        if (!code_path(*picked, out.game_library)) return false;
    } else if (const Value* g = player->find("game"); g != nullptr && !g->as_string().empty() && !code_path(*g, out.game_library)) {
        return false;
    }
    if (c.code.contains("csharp/Jage.Runtime.dll")) out.runtime_assembly = platform::join(verified, "csharp/Jage.Runtime.dll");
    if (const Value* code = player->find("code"); code != nullptr && code->type() == Type::String) out.code = code->as_string();
    // game code opens native libraries of the build by name, a shipped build nothing else (manual 22, "Native libraries")
    out.native_libraries.clear();
    for (const auto& [path, bytes] : c.code) {
        const std::string_view file = platform::file_name(path);
        if (!path.starts_with("csharp/") && !scripting::native_library_extension(file).empty())
            out.native_libraries.emplace_back(std::string(file), in_package(path) ? package_load_path(c.dir, path) : in_place.contains(path) ? platform::canonical_path(listed_file_path(c.dir, path)) : platform::join(verified, path));
    }
    scripting::set_native_library_rule({!out.development, out.native_libraries});
    return true;
}

void Content::set_failure_handler(std::function<void(const std::string&)> handler) { impl_->on_failure = std::move(handler); }

void Content::set_key(std::string_view pack, const PackKey& key) {
    const std::lock_guard lock(impl_->key_mutex);
    impl_->keys[std::string(pack)] = key;
}

void Content::mount(std::string_view root) {
    if (!mounted_.empty()) {
        platform::unmount(mounted_);
        assets::forget_pack_fp_config(mounted_);
    }
    mounted_ = platform::normalize(root);
    platform::mount(mounted_, impl_);
    // the packs' relaxed keys carry their producer's configuration; a manifest without one names a build from before it
    const Value* id = impl_->manifest.find("identity");
    const Value* fp = id != nullptr ? id->find("fp_config") : nullptr;
    assets::set_pack_fp_config(mounted_, fp != nullptr && fp->type() == Type::String ? fp->as_string() : std::string());
}

bool Content::read(std::string_view path, std::vector<std::uint8_t>& out, std::string& error) const {
    const Impl::File* f = impl_->find(path);
    if (f == nullptr) { error = "no " + std::string(path) + " in the build"; return false; }
    return impl_->read_file(*f, out, error);
}

bool Content::read_hash(const core::Sha256& hash, std::vector<std::uint8_t>& out, std::string& error) const {
    for (std::size_t i = 0; i < impl_->slots.size(); ++i) {
        const Pack* pack = impl_->pack_at(i, error);
        if (pack == nullptr) return false;
        if (const PackEntry* e = pack->find(hash)) return impl_->read_entry(i, *pack, *e, hash.hex(), out, error);
    }
    error = "no package " + hash.hex() + " in the build";
    return false;
}

bool Content::verify_rest(std::int64_t pause_ns, std::string& error) { return impl_->verify_rest(pause_ns, error); }

bool Content::check_worlds(std::string& error) const { return impl_->check_worlds(error); }

void Content::start_background_check() {
    Impl& c = *impl_;
    if (c.background.joinable) return;
    const auto run = [](void* p) {
        Impl& self = *static_cast<Impl*>(p);
        platform::set_current_thread_name("jage-verify");
        if (!platform::set_current_thread_priority(platform::ThreadPriority::Low))
            core::emit(core::Severity::Info, "build", "the verify thread keeps its priority: the system refused Low");
        const std::int64_t began = platform::monotonic_ns();
        std::string error;
        if (!self.verify_rest(kBackgroundPauseNs, error)) {
            core::emit(core::Severity::Error, "build", "the background check: " + error);
            if (self.on_failure) self.on_failure(error);
            return;
        }
        if (!self.tally->background_done.load()) return;
        char text[200];
        std::snprintf(text, sizeof text, "the background check hashed the packs' %llu chunks and %llu files no read had reached (%.1f MiB) in %.1f s: every file matches the manifest",
                      static_cast<unsigned long long>(self.tally->background_chunks.load()), static_cast<unsigned long long>(self.tally->background_files.load()),
                      static_cast<double>(self.tally->background_bytes.load()) / static_cast<double>(kMiB), static_cast<double>(platform::monotonic_ns() - began) / 1e9);
        core::emit(core::Severity::Info, "build", text);
    };
    if (platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{256} << 10, run, impl_.get(), c.background)) return;
    // an unchecked run is no run: the game ends as it does at a mismatch
    const std::string error = "the background check did not start, so the files no read reaches cannot be checked";
    core::emit(core::Severity::Error, "build", error);
    if (c.on_failure) c.on_failure(error);
}

void Content::wait_background_check() {
    if (impl_->background.joinable) platform::join_thread(impl_->background);
}

void detail::set_inflate_ahead_hook(std::function<void(const core::Sha256& package)> hook) {
    const std::lock_guard lock(g_inflate_ahead_hook_mutex);
    g_inflate_ahead_hook = std::move(hook);
}

JAGE_MEMORY_POOL("inflate-ahead", "build", "pack packages inflated ahead of their first read and not taken yet", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return g_inflate_ahead_held.load(std::memory_order_relaxed); });

void Content::Impl::run_ahead() {
    platform::set_current_thread_name("jage-inflate");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::Low))
        core::emit(core::Severity::Info, "build", "the inflate-ahead thread keeps its priority: the system refused Low");
    // the atlas pages the sprite table names: what the first frame's sprites bind; a by-path blob waits for its own read
    std::string error;
    std::vector<std::uint8_t> text;
    assets::SpriteBuildTable table;
    const File* tf = find(ahead_table);
    if (tf == nullptr || !read_file(*tf, text, error) || !assets::parse_sprite_build_table(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()), table, error)) return;
    struct Planned { std::size_t pack = 0; const PackEntry* entry = nullptr; };
    std::vector<Planned> order;
    for (const assets::SpriteBuildAtlas& a : table.atlases) {
        const std::string hex = a.key.hex();
        const File* f = find("cache/derived/" + hex.substr(0, 2) + "/" + hex);
        if (f == nullptr || !is_ahead_pack(f->pack)) continue;
        const PackEntry* e = packs[f->pack]->find(f->hash);
        const auto same = [&](const Planned& x) { return x.pack == f->pack && x.entry == e; };
        if (e != nullptr && e->compression == Compression::Deflate && !e->encrypted && std::find_if(order.begin(), order.end(), same) == order.end()) order.push_back({f->pack, e});
    }
    std::sort(order.begin(), order.end(), [](const Planned& a, const Planned& b) { return a.pack != b.pack ? a.pack < b.pack : a.entry->offset < b.entry->offset; });
    std::uint64_t planned = 0;
    std::size_t n = 0;
    while (n < order.size() && planned + order[n].entry->size <= kInflateAheadBytes) planned += order[n++].entry->size;
    order.resize(n);
    if (order.empty()) return;
    const auto ahead_less = [](const Ahead& a, const Ahead& b) { return a.pack != b.pack ? a.pack < b.pack : a.entry->hash.bytes < b.entry->hash.bytes; };
    {
        const std::lock_guard lock(ahead_mutex);
        if (ahead_ended) return;
        ahead.resize(order.size());
        for (std::size_t i = 0; i < order.size(); ++i) { ahead[i].pack = order[i].pack; ahead[i].entry = order[i].entry; }
        std::sort(ahead.begin(), ahead.end(), ahead_less);
        ahead_on.store(true, std::memory_order_release);
    }
    // in pack order, one page after the other
    for (const Planned& item : order) {
        const Ahead key{item.pack, item.entry, 0, false, {}};
        Ahead& a = *std::lower_bound(ahead.begin(), ahead.end(), key, ahead_less);
        {
            const std::lock_guard lock(ahead_mutex);
            if (ahead_ended) return;
            if (a.state != 0) continue;
            a.state = 1;
        }
        const std::int64_t began = platform::monotonic_ns();
        std::vector<std::uint8_t> bytes;
        const bool ok = packs[item.pack]->read(*a.entry, nullptr, bytes, error);
        ahead_ns.fetch_add(static_cast<std::uint64_t>(platform::monotonic_ns() - began), std::memory_order_relaxed);
        {
            std::function<void(const core::Sha256&)> hook;
            { const std::lock_guard lock(g_inflate_ahead_hook_mutex); hook = g_inflate_ahead_hook; }
            if (hook) hook(a.entry->hash);
        }
        {
            const std::lock_guard lock(ahead_mutex);
            (ok ? ahead_inflated : ahead_failed).fetch_add(1, std::memory_order_relaxed);
            if (ok) ahead_bytes.fetch_add(bytes.size(), std::memory_order_relaxed);
            if (ahead_ended) {
                a.state = 3;
                ahead_dropped.fetch_add(1, std::memory_order_relaxed);
            } else {
                // a failed read keeps no bytes: the read that asks reads the page itself and reports what is wrong with it
                a.state = 2;
                a.ok = ok;
                if (ok) {
                    a.bytes = std::move(bytes);
                    g_inflate_ahead_held.fetch_add(a.bytes.size(), std::memory_order_relaxed);
                }
            }
        }
        ahead_cv.notify_all();
    }
}

bool Content::Impl::take_ahead(std::size_t pack, const PackEntry& e, std::vector<std::uint8_t>& out) const {
    const Ahead key{pack, &e, 0, false, {}};
    const auto it = std::lower_bound(ahead.begin(), ahead.end(), key, [](const Ahead& a, const Ahead& b) { return a.pack != b.pack ? a.pack < b.pack : a.entry->hash.bytes < b.entry->hash.bytes; });
    if (it == ahead.end() || it->pack != pack || it->entry != &e) return false;
    Ahead& a = const_cast<Ahead&>(*it);
    std::unique_lock lock(ahead_mutex);
    if (a.state == 0) {
        a.state = 3;  // the read came before the job: it reads the package itself and the job skips it
        return false;
    }
    if (a.state == 1) {
        const std::int64_t began = platform::monotonic_ns();
        ahead_waited.fetch_add(1, std::memory_order_relaxed);
        ahead_cv.wait(lock, [&a] { return a.state != 1; });
        ahead_wait_ns.fetch_add(static_cast<std::uint64_t>(platform::monotonic_ns() - began), std::memory_order_relaxed);
    }
    if (a.state != 2) return false;
    a.state = 3;
    if (!a.ok) return false;
    g_inflate_ahead_held.fetch_sub(a.bytes.size(), std::memory_order_relaxed);
    out = std::move(a.bytes);
    a.bytes = {};
    ahead_taken.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void detail::set_read_ahead_hook(std::function<void(const StartRead& asked)> hook, std::uint64_t limit) {
    const std::lock_guard lock(g_inflate_ahead_hook_mutex);
    g_read_ahead_hook = std::move(hook);
    g_read_ahead_limit = limit;
}

// The files' blocks in the order of the packs, each one's wanted parts in as few reads as PackBlock::ranges makes of them.
std::size_t Content::Impl::read_ahead_files(std::span<const std::string> paths, std::uint64_t limit, std::span<std::uint64_t> asked) const {
    struct Part { std::size_t pack; const PackEntry* entry; };
    std::vector<Part> parts;
    std::uint64_t bytes = 0;
    std::size_t through = 0;
    for (; through < paths.size(); ++through) {
        asked[through] = 0;
        const File* f = paths[through].empty() ? nullptr : find(paths[through]);
        std::string error;
        const Pack* pack = f != nullptr ? pack_at(f->pack, error) : nullptr;  // one that does not open says so at the read
        const PackEntry* e = pack != nullptr ? pack->find(f->hash) : nullptr;
        if (e == nullptr || e->stored == 0) continue;
        if (bytes != 0 && bytes + e->stored > limit) break;
        bytes += asked[through] = e->stored;
        parts.push_back({f->pack, e});
    }
    std::ranges::sort(parts, [](const Part& a, const Part& b) { return a.pack != b.pack ? a.pack < b.pack : a.entry->offset < b.entry->offset; });
    std::function<void(const StartRead&)> hook;
    { const std::lock_guard lock(g_inflate_ahead_hook_mutex); hook = g_read_ahead_hook; }
    std::vector<std::uint8_t> wanted;
    for (std::size_t i = 0; i < parts.size();) {
        const std::size_t of = parts[i].pack;
        const Pack& pack = *packs[of];
        const PackBlock block = pack.block(*parts[i].entry);
        const std::uint64_t end = std::max(block.offset + block.size, parts[i].entry->offset + 1);
        wanted.assign(block.parts.size(), 0);
        for (; i < parts.size() && parts[i].pack == of && parts[i].entry->offset < end; ++i) {
            const auto at = std::ranges::lower_bound(block.parts, parts[i].entry->offset, {}, &PackEntry::offset);
            if (at != block.parts.end() && at->offset == parts[i].entry->offset) wanted[static_cast<std::size_t>(at - block.parts.begin())] = 1;
        }
        for (const PackRange& r : block.ranges(wanted)) {
            if (hook) hook({of, r.offset, r.size});
            pack.read_ahead(r);
        }
    }
    return through;
}

// One pack's ranges in pieces: at most two are asked for and not there yet, so an end or a slow disk leaves little behind it.
bool Content::Impl::read_ahead_pack(std::size_t pack, std::span<const StartRead> ranges, std::uint64_t& left) {
    if (left == 0) return true;
    // A separate mapping keeps the game's reads independent of this thread.
    platform::MappedFile file;
    if (!file.open(platform::join(dir, slots[pack].file)) || file.bytes().size() != slots[pack].size) return true;
    std::vector<StartRead> pieces;
    for (const StartRead& r : ranges)
        for (std::uint64_t at = 0; at < r.size && left != 0;) {
            const std::uint64_t n = std::min({r.size - at, kReadAheadPiece, left});
            pieces.push_back({r.pack, r.offset + at, n});
            at += n;
            left -= n;
        }
    std::function<void(const StartRead&)> hook;
    { const std::lock_guard lock(g_inflate_ahead_hook_mutex); hook = g_read_ahead_hook; }
    std::uint64_t waiting = 0;
    std::size_t asked = 0;
    for (const StartRead& piece : pieces) {
        for (; asked < pieces.size() && (waiting == 0 || waiting + pieces[asked].size <= 2 * kReadAheadPiece); ++asked) {
            if (read_ahead_ended()) return false;
            if (hook) hook(pieces[asked]);
            file.read_ahead(static_cast<std::size_t>(pieces[asked].offset), static_cast<std::size_t>(pieces[asked].size));
            waiting += pieces[asked].size;
        }
        // a byte of each page waits for the page
        const volatile std::uint8_t* const bytes = file.bytes().data() + piece.offset;
        for (std::uint64_t at = 0; at < piece.size; at += 4096) (void)bytes[at];
        file.unload(static_cast<std::size_t>(piece.offset), static_cast<std::size_t>(piece.size));
        waiting -= piece.size;
        reading_bytes.fetch_add(piece.size, std::memory_order_relaxed);
    }
    return true;
}

void Content::Impl::run_read_ahead() {
    platform::set_current_thread_name("jage-read-ahead");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::Low))
        core::emit(core::Severity::Info, "build", "the read-ahead thread keeps its priority: the system refused Low");
    const std::uint64_t memory = platform::memory_allowance().bytes();
    std::uint64_t left = memory == 0 ? kReadAheadBytes / 4 : std::min(kReadAheadBytes, memory / 8);
    { const std::lock_guard lock(g_inflate_ahead_hook_mutex); left = std::min(left, g_read_ahead_limit); }
    const auto began = platform::monotonic_ns();
    std::int64_t idle = 0;
    // the packs every device reads first; of the texture packs only the one of the format the device took, once that is known
    const auto pass = [&](bool textures, std::string_view format) {
        for (std::size_t i = 0; i < start_reads.size();) {
            std::size_t end = i;
            while (end < start_reads.size() && start_reads[end].pack == start_reads[i].pack) ++end;
            const std::size_t pack = static_cast<std::size_t>(start_reads[i].pack);
            const std::string& of = slots[pack].texture_format;
            if (textures ? !of.empty() && of == format : of.empty())
                if (!read_ahead_pack(pack, std::span(start_reads).subspan(i, end - i), left)) return false;
            i = end;
        }
        return true;
    };
    bool whole = pass(false, {});
    if (whole && std::ranges::any_of(start_reads, [&](const StartRead& r) { return !slots[static_cast<std::size_t>(r.pack)].texture_format.empty(); })) {
        const std::int64_t waits = platform::monotonic_ns();
        std::string format;
        {
            std::unique_lock lock(reading_mutex);
            reading_cv.wait(lock, [&] { return reading_ended || reading_format_known; });
            whole = !reading_ended;
            format = reading_format;
        }
        idle = platform::monotonic_ns() - waits;
        if (whole) whole = pass(true, format);
    }
    reading_ns.store(static_cast<std::uint64_t>(platform::monotonic_ns() - began - idle), std::memory_order_relaxed);
    reading_done.store(true, std::memory_order_release);
    char text[200];
    std::snprintf(text, sizeof text, "read ahead %.1f of the %.1f MiB the start reads (%zu ranges) on a low-priority thread in %.1f ms%s", static_cast<double>(reading_bytes.load()) / static_cast<double>(kMiB),
                  static_cast<double>(start_read_bytes) / static_cast<double>(kMiB), start_reads.size(), static_cast<double>(reading_ns.load()) / 1e6, whole ? "" : ", ended before the rest");
    core::emit(core::Severity::Info, "build", text);
}

void Content::read_ahead() {
    Impl& c = *impl_;
    if (c.reading.joinable || c.start_reads.empty()) return;
    const auto run = [](void* self) { static_cast<Impl*>(self)->run_read_ahead(); };
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{256} << 10, run, impl_.get(), c.reading))
        core::emit(core::Severity::Info, "build", "the read-ahead thread did not start: the start reads its packs page by page");
}

void Content::read_ahead_textures(std::string_view format) {
    {
        const std::lock_guard lock(impl_->reading_mutex);
        impl_->reading_format = std::string(format);
        impl_->reading_format_known = true;
    }
    impl_->reading_cv.notify_all();
}

void Content::end_read_ahead() {
    {
        const std::lock_guard lock(impl_->reading_mutex);
        impl_->reading_ended = true;
    }
    impl_->reading_cv.notify_all();
}

ReadAheadCounters Content::read_ahead_counters() const {
    const Impl& c = *impl_;
    ReadAheadCounters k;
    k.done = c.reading_done.load(std::memory_order_acquire);
    k.ranges = c.start_reads.size();
    k.listed_bytes = c.start_read_bytes;
    k.skipped = c.start_reads_skipped;
    k.read_bytes = c.reading_bytes.load(std::memory_order_relaxed);
    k.read_ns = c.reading_ns.load(std::memory_order_relaxed);
    return k;
}

std::span<const StartRead> Content::start_reads() const noexcept { return impl_->start_reads; }

void Content::inflate_ahead(std::string_view pack, std::string_view sprite_table) {
    Impl& c = *impl_;
    if (c.ahead_thread.joinable) return;
    c.ahead_packs.clear();
    const auto add_pack = [&](std::string_view name) {
        std::size_t at = c.slots.size();
        for (std::size_t i = 0; i < c.slots.size(); ++i)
            if (c.slots[i].name == name && !c.slots[i].absent) at = i;
        if (at == c.slots.size() || c.is_ahead_pack(at)) return;
        std::string error;
        if (c.pack_at(at, error) != nullptr) c.ahead_packs.push_back(at);  // a bad pack fails at its first read
    };
    add_pack(pack);
    if (pack != kSpritePack) add_pack(kSpritePack);
    if (c.ahead_packs.empty()) return;
    c.ahead_table = std::string(sprite_table);
    const auto run = [](void* self) { static_cast<Impl*>(self)->run_ahead(); };
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{256} << 10, run, impl_.get(), c.ahead_thread))
        core::emit(core::Severity::Info, "build", "the inflate-ahead thread did not start: each sprite page inflates at its read");
}

void Content::end_inflate_ahead() {
    Impl& c = *impl_;
    if (!c.ahead_thread.joinable) return;
    {
        const std::lock_guard lock(c.ahead_mutex);
        if (c.ahead_ended) return;
        c.ahead_ended = true;
        for (Impl::Ahead& a : c.ahead) {
            if (a.state != 0 && a.state != 2) continue;
            g_inflate_ahead_held.fetch_sub(a.bytes.size(), std::memory_order_relaxed);
            a.bytes = {};
            a.state = 3;
            c.ahead_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const InflateAheadCounters k = inflate_ahead_counters();
    std::string pack_label;
    for (const std::size_t idx : c.ahead_packs) {
        if (!c.ahead.empty() && std::none_of(c.ahead.begin(), c.ahead.end(), [idx](const Impl::Ahead& a) { return a.pack == idx; })) continue;
        if (!pack_label.empty()) pack_label += " + ";
        pack_label += c.slots[idx].name;
    }
    if (pack_label.empty() && !c.ahead_packs.empty()) pack_label = c.slots[c.ahead_packs.front()].name;
    char text[320];
    std::snprintf(text, sizeof text, "%s inflated ahead: %llu of %llu sprite pages (%.2f MiB) on a low-priority thread in %.1f ms, %llu taken by reads (%llu waited %.1f ms), %llu dropped; %llu inflated by their read in %.1f ms",
                  pack_label.c_str(), static_cast<unsigned long long>(k.inflated), static_cast<unsigned long long>(k.queued), static_cast<double>(k.inflated_bytes) / static_cast<double>(kMiB),
                  static_cast<double>(k.inflate_ns) / 1e6, static_cast<unsigned long long>(k.taken), static_cast<unsigned long long>(k.waited), static_cast<double>(k.wait_ns) / 1e6,
                  static_cast<unsigned long long>(k.dropped), static_cast<unsigned long long>(k.on_read), static_cast<double>(k.on_read_ns) / 1e6);
    core::emit(core::Severity::Info, "build", text);
}

InflateAheadCounters Content::inflate_ahead_counters() const {
    const Impl& c = *impl_;
    InflateAheadCounters k;
    if (c.ahead_on.load(std::memory_order_acquire)) k.queued = c.ahead.size();
    k.inflated = c.ahead_inflated.load();
    k.failed = c.ahead_failed.load();
    k.inflated_bytes = c.ahead_bytes.load();
    k.inflate_ns = c.ahead_ns.load();
    k.taken = c.ahead_taken.load();
    k.waited = c.ahead_waited.load();
    k.wait_ns = c.ahead_wait_ns.load();
    k.dropped = c.ahead_dropped.load();
    k.on_read = c.on_read.load();
    k.on_read_ns = c.on_read_ns.load();
    return k;
}

VerifyCounters Content::counters() const {
    const Impl& c = *impl_;
    const Tally& t = *c.tally;
    VerifyCounters v;
    v.manifest_bytes = t.manifest;
    v.code_bytes = t.code.load();
    v.table_bytes = t.tables.load();
    v.file_bytes = t.file_bytes.load();
    v.files = t.files.load();
    v.background_bytes = t.background_bytes.load();
    v.background_chunks = t.background_chunks.load();
    v.background_files = t.background_files.load();
    v.background_done = t.background_done.load();
    v.packs = c.slots.size();
    v.pack_file_bytes = t.pack_files;
    for (std::size_t i = 0; i < c.slots.size(); ++i) {
        if (!c.pack_open[i].load(std::memory_order_acquire)) continue;
        const Pack& p = *c.packs[i];
        ++v.packs_open;
        v.pack_bytes += p.read_bytes();
        v.packages += p.read_packages();
        v.package_hash_bytes += p.package_hash_bytes();
        v.pack_region_bytes += p.table_offset();
        v.chunks += p.chunk_count();
    }
    return v;
}

bool verify_build(std::string_view build, std::string_view public_key, VerifyReport& out, std::string& error) {
    out = VerifyReport{};
    const std::string dir = layout_directory(build);
    std::vector<std::uint8_t> bytes;
    std::string signature;
    if (!platform::read_file(platform::join(dir, "manifest.json"), bytes) || !platform::read_text(platform::join(dir, "manifest.sig"), signature)) { error = "no manifest.json and manifest.sig in " + dir; return false; }
    while (!signature.empty() && (signature.back() == '\n' || signature.back() == '\r')) signature.pop_back();
    if (!verify_signature(public_key, bytes, signature)) { error = "the build's manifest does not verify against the key: the files are damaged or were changed"; return false; }
    Value m;
    core::json::ParseError perr;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), m, perr)) { error = "manifest.json: " + perr.message; return false; }
    const Value* files = m.find("files");
    const Value* packs = m.find("packs");
    const Value* id = m.find("identity");
    if (files == nullptr || packs == nullptr || id == nullptr || files->type() != Type::Array || packs->type() != Type::Array || id->type() != Type::Object) { error = "manifest.json lacks identity, packs or files"; return false; }
    if (const Value* b = id->find("build")) out.build = b->as_string();
    out.platform = detail::string_or_empty(*id, "platform");
    out.version = detail::string_or_empty(*id, "version");
    // what the player refuses is no intact build, whatever its hashes say
    const Value* version = m.find("version");
    const std::int64_t v = version != nullptr && version->is_number() ? version->as_int() : 0;
    if (v != kManifestVersion) out.mismatches.push_back("manifest.json is version " + std::to_string(v) + ": the player of engine " + std::string(core::version_string()) + " starts version " + std::to_string(kManifestVersion) + " only");
    for (std::size_t i = 0; i < files->as_array().size(); ++i) {
        const Value& f = files->as_array()[i];
        const std::string where = "manifest.json file " + std::to_string(i);
        Listed l;
        std::string hash;
        if (!detail::object_at(f, where, error) || !detail::string_member(f, "path", where, l.path, error) || !detail::string_member(f, "class", where, l.cls, error) || !detail::string_member(f, "hash", where, hash, error) || !detail::size_member(f, "size", where, l.size, error)) return false;
        if (!parse_hex_hash(hash, l.hash) || !detail::inside_build(l.path) || !detail::parent_step_allowed(dir, l.path)) { error = "manifest.json lists " + l.path + " badly"; return false; }
        ++out.files;
        if (const Value* sv = f.find("signed"); sv != nullptr && sv->type() == Type::Bool && sv->as_bool()) {
            if (!platform::exists(listed_file_path(dir, l.path))) out.mismatches.push_back(l.path + " is missing");
            continue;
        }
        std::string mismatch;
        if (!hash_paced(dir, l, 0, nullptr, mismatch)) out.mismatches.push_back(mismatch);
        out.bytes += l.size;
    }
    for (const char* cls : {"runtime", "code", "content"})
        if (const Value* h = id->find(cls); h == nullptr || h->as_string() != class_hash(*files, cls)) out.mismatches.push_back(std::string("the manifest's ") + cls + " identity does not match its files");
    for (std::size_t i = 0; i < packs->as_array().size(); ++i) {
        const Value& p = packs->as_array()[i];
        const std::string where = "manifest.json pack " + std::to_string(i);
        std::string file, table, name;
        std::uint64_t size = 0;
        if (!detail::object_at(p, where, error) || !detail::string_member(p, "file", where, file, error) || !detail::size_member(p, "size", where, size, error) || !detail::string_member(p, "table", where, table, error) || !detail::string_member(p, "name", where, name, error)) return false;
        if (!detail::inside_build(file)) { error = "manifest.json lists " + file + " badly"; return false; }
        ++out.packs;
        Pack pack;
        std::string perror;
        if (!pack.open(platform::join(dir, file), perror)) { out.mismatches.push_back(file + ": " + perror.substr(perror.find(": ") == std::string::npos ? 0 : perror.find(": ") + 2)); continue; }
        if (pack.size() != size || pack.table_hash().hex() != table) { out.mismatches.push_back(file + " does not match the manifest: its table or its size differs"); continue; }
        if (pack.version() < 2) { out.mismatches.push_back(file + " is a pack of version " + std::to_string(pack.version()) + " without chunk hashes: the player refuses it"); continue; }
        for (std::size_t c = 0; c < pack.chunk_count(); ++c) {
            std::uint64_t hashed = 0;
            if (!pack.verify_chunk(c, hashed, perror)) out.mismatches.push_back(file + " does not match the manifest: " + perror);
            ++out.chunks;
        }
    }
    // the start's world check: every chunk package a world index names is in the content table
    if (out.mismatches.empty() && m.find("worlds") != nullptr) {
        Content content;
        std::string werror;
        if (!content.open(build, public_key, werror) || !content.check_worlds(werror)) out.mismatches.push_back(werror);
    }
    if (const std::string mac_bundle = bundle_of_layout(dir); !mac_bundle.empty() && platform::exists(platform::join(mac_bundle, "Contents/Info.plist"))) {
        std::string serror;
        if (!validate_apple_bundle_storage(mac_bundle, true, "", StorageSettings{}, serror)) out.mismatches.push_back(serror);
    } else if (dir.ends_with(".app") && platform::exists(platform::join(dir, "Info.plist"))) {
        std::string serror;
        if (!validate_apple_bundle_storage(dir, false, "", StorageSettings{}, serror)) out.mismatches.push_back(serror);
    }
    return true;
}

const Value& Content::manifest() const noexcept { return impl_->manifest; }
std::vector<std::string> Content::present_texture_formats() const {
    std::vector<std::string> out;
    for (const Impl::Slot& s : impl_->slots) {
        if (s.texture_format.empty() || s.absent) continue;
        if (std::find(out.begin(), out.end(), s.texture_format) == out.end()) out.push_back(s.texture_format);
    }
    if (out.empty()) return out;
    // a format without a pack in the manifest has every texture in the sprite packs
    for (const std::string& f : assets::TexturePacks{}.formats)
        if (std::none_of(impl_->slots.begin(), impl_->slots.end(), [&](const Impl::Slot& s) { return s.texture_format == f; })) out.push_back(f);
    return out;
}

bool Content::development_signed() const noexcept { return impl_->development; }
bool Content::development_build() const noexcept { return impl_->development_build; }

std::string Content::identity() const {
    const Value* id = impl_->manifest.find("identity");
    if (id == nullptr) return {};
    auto field = [&](const char* k) { const Value* v = id->find(k); return v == nullptr ? std::string() : v->as_string(); };
    const Value* seq = id->find("sequence");
    return field("product") + (field("version").empty() ? std::string() : " " + field("version")) + " release " + std::to_string(seq != nullptr ? seq->as_int() : 0) + " build " + field("build").substr(0, 12) + ", engine " + field("engine") + ", " + field("platform");
}

// jage streaming soak <build> <world>: the world's index and its packages through the build's verified reads, one hash pass each
namespace {
struct SoakBuild {
    Content content;
    std::vector<core::Sha256> packages;  // by chunk
};

bool open_soak_build(std::string_view build, std::string_view world, streaming::OpenedBuild& out, std::string& error) {
    auto b = std::make_shared<SoakBuild>();
    if (!b->content.open(layout_directory(build), trusted_manifest_key(build), error)) return false;
    const Value* worlds = b->content.manifest().find("worlds");
    std::string index_path;
    if (worlds != nullptr && worlds->type() == Type::Array)
        for (const Value& w : worlds->as_array())
            if (w.type() == Type::Object && detail::string_or_empty(w, "name") == world && detail::string_or_empty(w, "target") == "server") index_path = detail::string_or_empty(w, "index");
    if (index_path.empty()) { error = "the build has no server world named " + std::string(world); return false; }
    if (!b->content.read(index_path, out.index, error)) return false;
    std::string none;
    if (!b->content.read(streaming::far_terrain_path(index_path), out.far_terrain, none)) out.far_terrain.clear();
    streaming::WorldIndex index;
    if (!streaming::WorldIndex::parse(out.index, index, error)) return false;
    if (out.far_terrain.empty() && index.terrain_edge_count() > 0)
        core::emit(core::Severity::Warning, "build", "the world " + std::string(world) + " has terrain and this build has no far terrain for its server, so the server's clouds do not know the mountains its clients see: build it again (" + none + ")");
    b->packages.resize(index.unit_count());
    for (std::uint32_t c = 0; c < index.unit_count(); ++c)
        if (const streaming::PackageEntry* e = index.package(streaming::PackageTarget::Server, c); e != nullptr && e->present()) std::memcpy(b->packages[c].bytes.data(), e->sha256, 32);
    out.reader.context = b.get();
    out.reader.read = [](void* context, std::uint32_t chunk, std::vector<std::uint8_t>& bytes, std::string& message) {
        const SoakBuild& s = *static_cast<const SoakBuild*>(context);
        if (chunk >= s.packages.size()) { message = "no chunk " + std::to_string(chunk); return false; }
        return s.content.read_hash(s.packages[chunk], bytes, message);
    };
    out.keep = std::move(b);
    return true;
}

const bool g_soak_opener = (streaming::set_build_opener(&open_soak_build), true);

std::shared_ptr<void> mount_content(std::string_view build, std::string_view public_key, std::string_view root, std::string& error) {
    auto content = std::make_shared<Content>();
    if (!content->open(build, public_key, error)) return nullptr;
    content->mount(root);
    return content;
}

const bool g_content_mounter = (set_content_mounter(&mount_content), true);
std::atomic<PackageVerifier> g_package_verifier{nullptr};
}  // namespace

void set_package_verifier(PackageVerifier verifier) noexcept { g_package_verifier.store(verifier); }
PackageVerifier package_verifier() noexcept { return g_package_verifier.load(); }

bool check_release_packages(std::string_view project, std::string& error) {
    assets::ProjectPackages declared;
    if (!assets::read_project_packages(project, declared, error)) return false;
    if (declared.mode != assets::ProjectPackages::Mode::Dependencies || (!declared.has_lock && declared.rows.as_array().empty()) || (declared.has_lock && declared.lock.packages.empty()))
        return true;
    const PackageVerifier verify = package_verifier();
    if (verify == nullptr) {
        error = "a release build verifies the project's locked packages, and this binary holds no package verifier: build with jage, which links the package manager";
        return false;
    }
    return verify(project, error);
}

std::size_t prune_dead_verified_copies(std::string_view verified_root, std::string_view active_prefix, std::int64_t min_age_seconds) {
    std::vector<platform::FileInfo> siblings;
    if (!platform::list_directory(verified_root, siblings)) return 0;
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::int64_t min_age_ns = min_age_seconds > 0 ? min_age_seconds * 1'000'000'000LL : 0;
    std::size_t removed = 0;
    for (const platform::FileInfo& entry : siblings) {
        if (!entry.directory || entry.name == active_prefix) continue;
        const std::string sib = platform::join(verified_root, entry.name);
        const std::string origin_file = platform::join(sib, ".origin");
        std::string origin;
        if (!platform::read_text(origin_file, origin)) continue;
        while (!origin.empty() && (origin.back() == '\n' || origin.back() == '\r')) origin.pop_back();
        if (origin.empty()) continue;
        if (min_age_ns > 0) {
            platform::FileInfo st;
            if (!platform::stat(origin_file, st) || now_ns - st.modified_ns < min_age_ns) continue;
        }
        bool dead = !platform::exists(origin);
        if (!dead) {
            Value om;
            std::string oerr;
            if (read_json(origin, om, oerr)) {
                const Value* oid = om.find("identity");
                const Value* obuild = oid != nullptr ? oid->find("build") : nullptr;
                if (obuild != nullptr && obuild->type() == Type::String && !obuild->as_string().starts_with(entry.name)) dead = true;
            }
        }
        if (!dead) continue;
        std::vector<platform::FileInfo> inside;
        if (!platform::list_directory(sib, inside)) continue;
        bool in_use = false;
        for (const platform::FileInfo& f : inside) {
            if (f.directory || !f.name.starts_with(".hold-") || !f.name.ends_with(".lock")) continue;
            platform::FileLock probe;
            bool busy = false;
            if (!probe.acquire(platform::join(sib, f.name), &busy)) { in_use = true; break; }
        }
        if (!in_use && platform::remove_directory(sib)) ++removed;
    }
    return removed;
}


std::map<std::string, std::int64_t> current_derivation_versions() {
    return {
        {"astc", static_cast<std::int64_t>(assets::kAstcEncoderVersion)},
        {"audio", static_cast<std::int64_t>(assets::kAudioEncoderVersion)},
        {"clip", static_cast<std::int64_t>(animation::kClipEncoderVersion)},
        {"etc2", static_cast<std::int64_t>(assets::kEtc2EncoderVersion)},
        {"font", static_cast<std::int64_t>(assets::kFontEncoderVersion)},
        {"glyph_pages", static_cast<std::int64_t>(assets::kGlyphPageFormat)},
        {"impostor", static_cast<std::int64_t>(assets::kImpostorEncoderVersion)},
        {"mesh", static_cast<std::int64_t>(assets::kMeshEncoderVersion)},
        {"model_importer", static_cast<std::int64_t>(assets::kModelImporterVersion)},
        {"texture", static_cast<std::int64_t>(assets::kTextureEncoderVersion)},
        {"texture_importer", static_cast<std::int64_t>(assets::kTextureImporterVersion)},
    };
}

}  // namespace jage::build
