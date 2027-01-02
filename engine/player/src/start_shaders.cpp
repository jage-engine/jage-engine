#include "jage/player/start_shaders.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <utility>

#include "jage/build/metal_library.hpp"
#include "jage/core/command.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/metal_set.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/project.hpp"
#include "jage/splash/presenter.hpp"

namespace jage::player {
namespace {

using core::json::Value;

struct ProfileScope {
    std::string profile = shaders::default_profile();
    ~ProfileScope() { shaders::set_default_profile(profile); }
};
// The shader pipeline's log of every key it answers, as a file of the cache.
struct RequestLog {
    std::string file;
    explicit RequestLog(std::string to) : file(std::move(to)) { shaders::set_request_log(file); }
    ~RequestLog() { shaders::set_request_log({}); (void)platform::remove_file(file); }
    RequestLog(const RequestLog&) = delete;
    RequestLog& operator=(const RequestLog&) = delete;
};

std::string named(const shaders::CompileRequest& q) { return std::string(platform::file_name(q.source_path)) + " " + q.entry; }

// A file under a name the command writes that is not of `format`: somebody else's.
bool foreign(const std::string& file, std::string_view format) {
    std::string text;
    return platform::exists(file) && (!platform::read_text(file, text) || text.find(format) == std::string::npos);
}

// The picture before any content: the views, the stand-in surfaces, the last passes and the splash.
bool start_without_content(rhi::Device& device, renderer::Renderer& view, std::string& error) {
    std::vector<shaders::CompileRequest> asked = programs_of_views(view, device);
    std::ranges::move(view.stand_in_requests(), std::back_inserter(asked));
    const std::vector<shaders::CompileResult> made = shaders::compile_batch(asked);
    for (std::size_t i = 0; i < made.size(); ++i)
        if (!made[i].ok) { error = named(asked[i]) + " does not compile: " + made[i].diagnostics; return false; }
    if (!view.init(error)) { error = "the renderer does not start: " + error; return false; }
    (void)view.make_stand_in_surfaces();
    FirstPicture picture;
    picture.make(view, device);
    splash::census_stages(device);
    return true;
}

// The settings a start resolves for a tier: what the host asks, without a player's choices.
renderer::QualityResolution start_quality(const rhi::Device& device, std::string_view tier, const Value* settings) {
    renderer::QualityRequest q;
    q.project_settings = settings;
    q.tier = tier;
    q.platform = core::platform_descriptor::kName;
    q.capabilities = &device.capabilities();
    return renderer::resolve_quality(q);
}
void use_shader_profile(const renderer::QualityResolution& quality) {
    const Value* const profile = quality.keys.find("shaders.profile");
    shaders::set_default_profile(profile == nullptr || profile->as_string() == "default" ? std::string() : profile->as_string());
}

bool start_with_project(rhi::Device& device, scene::Project& project, std::string_view tier, std::string& error) {
    const renderer::QualityResolution quality = start_quality(device, tier, &project.settings());
    use_shader_profile(quality);
    renderer::Renderer view(device);
    if (!view.init(error)) { error = "the renderer does not start: " + error; return false; }
    renderer::RenderSettings settings = quality.settings;
    std::vector<std::string> issues;
    if (!renderer::apply_renderer_json(view, quality.renderer, project.folder(), settings, issues)) { error = issues.empty() ? std::string("its renderer settings do not apply") : issues.front(); return false; }
    if (!renderer::bind_material_assets(view, project, error, {}, {}, true)) return false;
    renderer::ShaderCensus census = renderer::shader_census_from_json(project.settings());
    renderer::scan_census_content(project, census);
    (void)renderer::census_every_scene(view, settings, census);
    return true;
}

// The log's lines: <key>\t<ok|failed|missing>\t<request line>.
bool read_log(const std::string& file, std::map<std::uint64_t, std::string>& programs, std::string& error) {
    std::string text;
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        const std::size_t first = line.find('\t'), second = first == std::string_view::npos ? first : line.find('\t', first + 1);
        if (second == std::string_view::npos) continue;
        const std::string request(line.substr(second + 1));
        if (line.substr(first + 1, second - first - 1) == "ok") {
            programs.emplace(std::strtoull(std::string(line.substr(0, first)).c_str(), nullptr, 16), request);
            continue;
        }
        shaders::CompileRequest q;
        error = shaders::parse_request_line(request, q) ? named(q) + " does not compile: " + shaders::compile(q).diagnostics : "a program does not compile: " + request;
        return false;
    }
    return true;
}

}  // namespace

std::vector<shaders::CompileRequest> programs_of_views(renderer::Renderer& renderer, rhi::Device& device) {
    std::vector<shaders::CompileRequest> asked = renderer.view_requests();
    for (const DeriveViewShaders& v : derive_view_shaders.all()) std::ranges::move(v.requests(renderer, device), std::back_inserter(asked));
    return asked;
}

bool compile_start_programs(const StartShadersDesc& desc, std::vector<StartProgram>& out, std::string& error) {
    out.clear();
    if (!shaders::compiler_available()) { error = "this program carries no shader compiler"; return false; }
    if (!platform::create_directories(shaders::cache_directory())) { error = "cannot create " + shaders::cache_directory(); return false; }
    const ProfileScope profile;
    const shaders::ScopedMetalQuadGuard guard(false);  // a start's frames draw without it
    const jobs::ScopedStart pool(desc.threads);
    const shaders::BatchScope warm;
    const RequestLog log(platform::join(shaders::cache_directory(), "start-programs.log"));
    for (const rhi::DeviceTable& table : desc.devices) {
        std::string why;
        if (!shaders::target_compiles(rhi::shader_target(table.capabilities.shader_code), why)) { error = why; return false; }
        rhi::DeviceDesc dd;
        dd.prefer_native = false;
        dd.table = &table;
        dd.name = "jage-start-shaders";
        const std::unique_ptr<rhi::Device> device = rhi::create_device(dd);
        if (device == nullptr) { error = "no null device for the table of " + table.capabilities.device_name; return false; }
        std::set<std::string> profiles;  // without content a tier decides the shader profile alone
        for (const std::string_view tier : renderer::kQualityTiers) {
            const auto at = [&](const std::string& what) { error = what + " (the " + std::string(tier) + " tier on " + table.capabilities.device_name + "): " + error; return false; };
            use_shader_profile(start_quality(*device, tier, nullptr));
            if (profiles.insert(shaders::default_profile()).second) {
                renderer::Renderer view(*device);
                if (!start_without_content(*device, view, error)) return at("the start");
            }
            for (const std::string& folder : desc.projects) {
                scene::Project project;
                if (!project.open(folder, error)) return at(folder);
                const shaders::ProjectRootScope root(project.resolved_root());
                if (!start_with_project(*device, project, tier, error)) return at(folder);
            }
        }
    }
    std::map<std::uint64_t, std::string> programs;
    if (!read_log(log.file, programs, error)) return false;
    for (auto& [key, request] : programs) out.push_back({key, std::move(request)});
    return true;
}

std::string own_programs_line(std::uint64_t compiled, const rhi::Device& device) {
    if (compiled == 0) return {};
    const std::string head = std::to_string(compiled) + (compiled == 1 ? " shader of this start was" : " shaders of this start were") + " compiled on this machine: ";
    build::StartSet set;
    std::string why;
    if (!build::read_start_set(shaders::shipped_directory(), set, &why)) return head + why;
    if (set.programs == 0) return head + build::start_set_line(set);
    std::vector<rhi::DeviceTable> tables;
    if (!rhi::engine_device_tables(device.capabilities().shader_code, tables, why)) return head + why;
    const rhi::TableMatch match = rhi::closest_table(tables, rhi::device_table(device, {}));
    if (match.device.empty()) return head + "the engine brings none for a " + std::string(rhi::backend_name(device.capabilities().backend)) + " device";
    if (match.differences.empty()) return head + "this project's materials and shader settings or the engine's shader files are others than those the engine brings compiled";
    constexpr std::size_t kNamed = 6;
    std::string differs;
    for (std::size_t i = 0; i < match.differences.size() && i < kNamed; ++i) differs += (i == 0 ? "" : ", ") + match.differences[i];
    if (match.differences.size() > kNamed) differs += " and " + std::to_string(match.differences.size() - kNamed) + " more";
    return head + "this device is another than " + match.device + ", whose shaders the engine brings (" + differs + ")";
}

std::string own_libraries_line(std::uint64_t from_text, const rhi::Device& device) {
    if (device.capabilities().backend != rhi::Backend::Metal || from_text == 0) return {};
    const std::string head = std::to_string(from_text) + (from_text == 1 ? " shader of this start was" : " shaders of this start were") + " compiled from Metal text by this system: ";
    build::StartSet set;
    std::string why;
    if (!build::read_start_set(shaders::shipped_directory(), set, &why)) return head + why;
    if (set.programs == 0 || set.libraries != set.programs) return head + build::start_set_line(set);
    return head + "the engine brings a library for each of its own, so these are the project's, or shader validation is on, which needs the text";
}

void log_own_shaders(const rhi::Device& device) {
    static std::atomic<std::uint64_t> compiled{0}, from_text{0};
    const std::uint64_t programs = shaders::compiled_here(), texts = rhi::compile_stats().shaders_from_source;
    for (const std::string& line : {own_programs_line(programs - compiled.exchange(programs), device), own_libraries_line(texts - from_text.exchange(texts), device)})
        if (!line.empty()) core::emit(core::Severity::Info, "player", line);
}

std::string start_folders_refusal(const StartFolders& f) {
    const auto same = [](const std::string& a, const std::string& b) {
        if (a.empty() || b.empty()) return false;
        const std::string there = platform::canonical_path(a);  // empty for a folder that is not there yet
        return platform::normalize(a) == platform::normalize(b) || (!there.empty() && there == platform::canonical_path(b));
    };
    if (same(f.out, f.cache)) return "--out and --cache are the same folder, " + f.out + ": the entries of other programs in the cache would be removed";
    if (same(f.metal_out, f.metal_set)) return "--metal-out and --metal-set are the same folder, " + f.metal_out + ": the set that is read would be written over";
    if (const std::string file = platform::join(f.out, build::kStartSetFile); foreign(file, build::kStartSetFormat)) return file + " was not written by this command, name another --out";
    if (f.metal_out.empty()) return {};
    const std::string set = platform::join(f.metal_out, build::kMetalSetFile);
    return foreign(set, rhi::kMetalSetFormat) ? set + " is of no set of Metal libraries, name another --metal-out" : std::string();
}

bool remove_old_programs(std::string_view folder, const std::set<std::string>& keep, std::string& error) {
    std::vector<platform::FileInfo> held;
    if (!platform::list_directory(folder, held)) { error = "cannot list " + std::string(folder); return false; }
    for (const platform::FileInfo& f : held) {
        const bool entry = f.name.size() == 20 && f.name.ends_with(".bin") && f.name.find_first_not_of("0123456789abcdef") == 16;
        if (!entry || f.directory || f.link || keep.contains(f.name)) continue;
        if (!platform::remove_file(platform::join(folder, f.name))) { error = "cannot remove the old " + f.name + " from " + std::string(folder); return false; }
    }
    return true;
}

namespace {

constexpr const char* kUsage = "usage: jage start-shaders --out <compiled-shaders> --cache <dir> [--project <dir>]... [--metal-out <dir>] [--metal-set <dir>] [--devices <file>] [--list]\n";

int refuse(const std::string& error) { std::printf("start-shaders: %s\n", error.c_str()); return 1; }

// `bytes` as `file`, left alone where it holds them.
bool settle(const std::string& file, std::span<const std::uint8_t> bytes) {
    std::vector<std::uint8_t> there;
    return (platform::read_file(file, there) && std::ranges::equal(there, bytes)) || platform::write_file(file, bytes);
}

struct Texts {
    std::vector<std::vector<std::uint8_t>> code;
    std::vector<std::string> names;
};

// A Metal library beside each text: this machine's compiler makes them, a set of an engine package answers where there is none.
bool bring_libraries(const Texts& texts, const std::string& out, const std::string& set_folder, const std::string& cache, build::StartSet& set, std::string& error) {
    const std::string minimum = rhi::metal_minimum_system();
    build::MetalToolchain toolchain;
    std::string unread, why;
    const bool own = build::find_metal_toolchain("/usr/bin/xcrun", minimum, toolchain, why);
    if (!set_folder.empty() && !build::read_metal_set(set_folder, toolchain.shipped, &unread)) { error = set_folder + " holds no Metal libraries" + (unread.empty() ? "" : ": " + unread); return false; }
    if (own && toolchain.shipped.identity != toolchain.identity) toolchain.shipped = {};
    if (!own) {
        toolchain.missing = why;
        toolchain.keep_source = true;
    }
    const std::string identity = own ? toolchain.identity : toolchain.shipped.identity;
    const std::vector<std::string> arguments = rhi::metal_compile_arguments(minimum);
    std::vector<std::string> keys;
    for (const std::vector<std::uint8_t>& t : texts.code) keys.push_back(rhi::metal_library_key(identity, arguments, t));
    const auto say = [&](std::size_t libraries) {
        set.libraries = libraries;
        set.compiler = libraries == 0 ? std::string() : identity;
        if (libraries == texts.code.size()) return;
        set.missing = std::string("the engine was built without Apple's Metal toolchain") + (set_folder.empty() ? "" : ", and the set it was given answers " + std::to_string(libraries));
        set.cure = toolchain.install + ", or configure with -DJAGE_METAL_SET=<share/jage/metal of an engine package>, and build again";
    };
    if (build::is_whole_metal_set(out, identity, keys)) {
        say(texts.code.size());
        return true;
    }
    std::vector<std::span<const std::uint8_t>> sources(texts.code.begin(), texts.code.end());
    std::vector<std::vector<std::uint8_t>> libraries;
    build::MetalCount count;
    const std::string kept = platform::join(cache, "metal");
    if (!build::metal_libraries(toolchain, sources, texts.names, kept, 0, libraries, count, error) || !build::sweep_metal_cache(kept, count.files, error)) return false;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> made;
    std::size_t answered = 0;
    for (std::size_t i = 0; i < libraries.size(); ++i) {
        if (!rhi::is_metal_library(libraries[i])) continue;
        ++answered;
        made.insert_or_assign(keys[i], std::move(libraries[i]));
    }
    say(answered);
    if (!made.empty()) return build::write_metal_libraries(made, identity, out, error);
    if (platform::exists(platform::join(out, build::kMetalSetFile)))  // an earlier run's
        for (const std::string_view name : {build::kMetalSetFile, build::kMetalSetStore}) (void)platform::remove_file(platform::join(out, name));
    return true;
}

int cmd_start_shaders(std::span<const std::string_view> args) {
    std::string out, metal_out, metal_set, cache, devices;
    StartShadersDesc desc;
    bool list = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string* const value = args[i] == "--out" ? &out : args[i] == "--metal-out" ? &metal_out : args[i] == "--metal-set" ? &metal_set : args[i] == "--cache" ? &cache : args[i] == "--devices" ? &devices : nullptr;
        if (args[i] == "--list") list = true;
        else if (i + 1 < args.size() && value != nullptr) *value = std::string(args[++i]);
        else if (i + 1 < args.size() && args[i] == "--project") desc.projects.emplace_back(args[++i]);
        else { std::printf("%s", kUsage); return 2; }
    }
    if (out.empty() || cache.empty()) { std::printf("%s", kUsage); return 2; }
    if (const std::string refusal = start_folders_refusal({out, cache, metal_out, metal_set}); !refusal.empty()) return refuse(refusal);
    std::string error, text;
    const shaders::TargetInfo* const target = shaders::target_for_graphics(rhi::backend_name(rhi::native_backend()));
    if (target == nullptr) return refuse("this system has no graphics backend with shaders");
    const rhi::ShaderCode code = target->code;
    if (devices.empty() ? !rhi::engine_device_tables(code, desc.devices, error) : !platform::read_text(devices, text) || !rhi::parse_device_tables(text, desc.devices, error))
        return refuse(error.empty() ? "cannot read " + devices : error);
    std::erase_if(desc.devices, [&](const rhi::DeviceTable& t) { return t.capabilities.shader_code != code; });
    if (desc.devices.empty()) return refuse("no device table of shader code " + std::string(target->name) + ": jage rhi-info --table <file> on such a device writes one");
    shaders::set_cache_directory(cache);
    std::vector<StartProgram> programs;
    if (!compile_start_programs(desc, programs, error)) return refuse(error);

    build::StartSet set;
    set.target = std::string(target->name);
    set.programs = programs.size();
    for (const rhi::DeviceTable& t : desc.devices) set.devices.push_back(t.capabilities.device_name);
    if (!platform::create_directories(out)) return refuse("cannot create " + out);
    Texts texts;
    std::set<std::string> files;
    for (const StartProgram& p : programs) {
        shaders::CompileRequest q;
        const std::string name = shaders::parse_request_line(p.request, q) ? named(q) : p.request, file = shaders::key_hex(p.key) + ".bin";
        shaders::CompileResult r;
        if (!shaders::read_entry(p.key, r)) return refuse("the cache holds no " + name + " (" + file + ")");
        if (!settle(platform::join(out, file), shaders::compiled_entry(r))) return refuse("cannot write " + name + " into " + out);
        files.insert(file);
        if (list) std::printf("%s\t%s\n", shaders::key_hex(p.key).c_str(), p.request.c_str());
        if (code != rhi::ShaderCode::Metal || metal_out.empty()) continue;
        texts.code.push_back(std::move(r.code));
        texts.names.push_back(name);
    }
    if (!remove_old_programs(out, files, error)) return refuse(error);
    if (!texts.code.empty() && !bring_libraries(texts, metal_out, metal_set, cache, set, error)) return refuse(error);
    const std::string said = build::start_set_text(set);
    if (!settle(platform::join(out, build::kStartSetFile), std::span(reinterpret_cast<const std::uint8_t*>(said.data()), said.size()))) return refuse("cannot write " + std::string(build::kStartSetFile) + " into " + out);
    std::printf("%s\n", build::start_set_line(set).c_str());
    return 0;
}

}  // namespace
}  // namespace jage::player

JAGE_COMMAND("start-shaders", "player", "compile the shaders a start of this engine asks for, on the engine's device tables, into the folders an engine brings; on a Mac their Metal libraries too",
             "--out <compiled-shaders> --cache <dir> [--project <dir>]... [--metal-out <dir>] [--metal-set <dir>] [--devices <file>] [--list]", &jage::player::cmd_start_shaders, None,
             {.paths = "out cache project metal-out metal-set devices", .flags = "list"});
