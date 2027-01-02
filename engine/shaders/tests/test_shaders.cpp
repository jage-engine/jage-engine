#include <algorithm>
#include <atomic>
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/work.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#include "library_sample.hpp"

#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <source_location>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if JAGE_SHADER_COMPILER
#include "../src/slang_compile.hpp"  // the Slang boundary's test hook
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <direct.h>
#else
#include <unistd.h>
#endif

namespace sh = jage::shaders;
namespace p = jage::platform;
using jage::shaders::test::swept;
using jage::shaders::test::swept_entry;
using jage::shaders::test::on_diagonal;

namespace {
// A test names the folder of the file it wrote as a search folder, as a caller that chose the file does (manual 07, "Shader roots").
sh::CompileResult compile_file(sh::CompileRequest req) {
    const std::string dir(p::parent_path(p::normalize(req.source_path)));
    req.search_paths.push_back(dir.empty() ? std::string(".") : dir);
    return sh::compile(req);
}
// compile_file of every request, side by side on the job pool
std::vector<sh::CompileResult> compile_files(std::vector<sh::CompileRequest> requests) {
    for (sh::CompileRequest& req : requests) {
        const std::string dir(p::parent_path(p::normalize(req.source_path)));
        req.search_paths.push_back(dir.empty() ? std::string(".") : dir);
    }
    const jage::jobs::ScopedStart own_jobs;
    std::vector<sh::CompileResult> results = sh::compile_batch(requests);
    JAGE_CHECK(results.size() == requests.size());
    return results;
}
// Slang looks in the working directory first for a module it is asked for by name; a test that pins that changes it and restores it.
bool change_directory(const std::string& directory) {
#if defined(_WIN32)
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, directory.data(), static_cast<int>(directory.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, directory.data(), static_cast<int>(directory.size()), wide.data(), n);
    return _wchdir(wide.c_str()) == 0;
#else
    return ::chdir(directory.c_str()) == 0;
#endif
}

// Restores the global shader cache directory on scope exit so a test's temp folder never leaks into later tests.
struct ScopedCacheDir {
    std::string previous = sh::cache_directory();
    ~ScopedCacheDir() { sh::set_cache_directory(previous); }
};

// A source that reaches a file through a form the key scan does not follow fails the compile, names the file and caches nothing.
void check_unhashed_form(const char* tag, const std::string& main_text, const std::vector<std::pair<std::string, std::string>>& files, const char* named) {
    const jage::test::TempDir base_tmp_1("shader-unhashed", false);
    const ScopedCacheDir restore_cache;
    const std::string& base = base_tmp_1.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(p::join(base, "lib")));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"), main_text));
    for (const auto& [name, text] : files) JAGE_CHECK(p::write_text(p::join(base, name), text));
    sh::CompileRequest req;
    req.source_path = p::join(base, "main.slang");
    req.search_paths.push_back(p::join(base, "lib"));
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    for (int round = 0; round < 2; ++round) {  // the second compile would be a cache hit if the first had stored its result
        const sh::CompileResult r = compile_file(req);
        if (r.ok || r.diagnostics.find(named) == std::string::npos) std::printf("    %s: ok %d, %s\n", tag, r.ok ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(!r.ok && !r.from_cache && r.diagnostics.find(named) != std::string::npos);
    }
    JAGE_CHECK(p::remove_directory(base));
}


// A comment between a directive and its path hides nothing from the key scan: an edit of the file changes the key and the code.
void check_key_follows(const char* tag, const std::string& main_text, const std::string& file, const std::string& head) {
    const jage::test::TempDir base_tmp_2("shader-comment", false);
    const ScopedCacheDir restore_cache;
    const std::string& base = base_tmp_2.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(p::join(base, "lib")));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"), main_text));
    auto compile_with = [&](const char* value) {
        JAGE_CHECK(p::write_text(p::join(base, file), head + "static const float kTint = " + value + ";\n"));
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.search_paths.push_back(p::join(base, "lib"));
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult first = compile_with("0.25");
    const sh::CompileResult changed = compile_with("0.75");
    if (!first.ok || !changed.ok) std::printf("    %s: %s%s\n", tag, first.diagnostics.c_str(), changed.diagnostics.c_str());
    JAGE_CHECK(first.ok && changed.ok && !changed.from_cache && changed.key != first.key && changed.code != first.code);
    JAGE_CHECK(p::remove_directory(base));
}

sh::CompileResult compile_test(const std::string& file, const char* entry, sh::Stage stage, sh::Target target, const char* profile, std::vector<std::string> defines = {}) {
    sh::CompileRequest req;
    req.source_path = p::join(JAGE_SHADER_TEST_DIR, file);
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = entry;
    req.stage = stage;
    req.target = target;
    req.profile = profile;
    req.defines = std::move(defines);
    return compile_file(req);
}
}  // namespace

// The library sweeps compile every entry, under a sanitizer one entry of each file, and those still hold every stage (manual 07, "Tests under a sanitizer").
JAGE_TEST(compile, a_sanitizer_library_sweep_compiles_one_entry_of_each_file_and_every_stage) {
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Spirv);
    const std::vector<sh::CompileRequest> compiled = swept(library);
    std::set<std::string> files, swept_files;
    std::set<int> stages, swept_stages;
    for (const sh::CompileRequest& r : library) { files.insert(r.source_path); stages.insert(static_cast<int>(r.stage)); }
    for (const sh::CompileRequest& r : compiled) { swept_files.insert(r.source_path); swept_stages.insert(static_cast<int>(r.stage)); }
    std::printf("    %zu of %zu library entries swept, %zu files, %zu of %zu stages\n", compiled.size(), library.size(), files.size(), swept_stages.size(), stages.size());
    JAGE_CHECK(library.size() > 150 && swept_files == files && swept_stages == stages);
    JAGE_CHECK(compiled.size() == (jage::test::sanitized() ? files.size() : library.size()));
    // the uniformity sweep's own walk picks the same entry of a file
    for (const sh::CompileRequest& r : compiled) {
        std::string text;
        JAGE_CHECK(p::read_text(r.source_path, text));
        const std::vector<std::pair<std::string, sh::Stage>> declared = sh::declared_entries(text);
        std::size_t picked = 0;
        for (std::size_t i = 0; i < declared.size(); ++i)
            if (swept_entry(p::file_name(r.source_path), i, declared.size()) && declared[i].first == r.entry) ++picked;
        JAGE_CHECK(picked == 1 || !jage::test::sanitized());
    }
}

JAGE_TEST(compile, every_target_reflection_and_cache) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_3("shader-cache", false);
    const std::string& dir = dir_tmp_3.path();
    sh::set_cache_directory(dir);
    const std::string src = p::join(sh::engine_library_path(), "probe.slang");
    JAGE_CHECK(p::exists(src));
    sh::CompileRequest req;
    req.source_path = src;
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    sh::CompileResult r = compile_file(req);
    JAGE_CHECK(r.ok && !r.from_cache && r.code.size() > 100 && r.code.size() % 4 == 0);
    JAGE_CHECK(r.inputs.size() == 3 && r.inputs[0].semantic == "POSITION" && r.inputs[2].components == 2);
    bool cam = false, tex = false, samp = false;
    for (const auto& b : r.bindings) {
        if (b.name == "gCamera") cam = b.kind == sh::BindingKind::ConstantBuffer && b.size == 128;
        if (b.name == "gBaseMap") tex = b.kind == sh::BindingKind::Texture;
        if (b.name == "gSampler") samp = b.kind == sh::BindingKind::Sampler;
    }
    JAGE_CHECK(cam && tex && samp);
    sh::CompileResult again = compile_file(req);
    JAGE_CHECK(again.ok && again.from_cache && again.code == r.code && again.bindings.size() == r.bindings.size() && again.inputs.size() == 3);
    req.entry = "fsMain"; req.stage = sh::Stage::Fragment; req.target = sh::Target::Metal;
    const sh::CompileResult m = compile_file(req);
    JAGE_CHECK(m.ok && std::string(m.code.begin(), m.code.end()).find("metal_stdlib") != std::string::npos);
    req.target = sh::Target::MetalViaSpirv;
    const sh::CompileResult m2 = compile_file(req);
    JAGE_CHECK(m2.ok && std::string(m2.code.begin(), m2.code.end()).find("metal_stdlib") != std::string::npos);
    req.entry = "csMain"; req.stage = sh::Stage::Compute; req.target = sh::Target::Spirv;
    const sh::CompileResult c = compile_file(req);
    JAGE_CHECK(c.ok && c.threadgroup.size() == 3 && c.threadgroup[0] == 64);
    req.entry = "nope";
    const sh::CompileResult bad = compile_file(req);
    JAGE_CHECK(!bad.ok && !bad.diagnostics.empty());
    JAGE_CHECK(!sh::slang_version().empty());
    JAGE_CHECK(p::remove_directory(dir));
}

// Bug: an edit of an included file alone kept the cache key, so the compile returned the stale result.
JAGE_TEST(compile, a_change_inside_an_included_file_changes_the_key_and_the_result) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_4("shader-include", false);
    const std::string& base = base_tmp_4.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string inc = p::join(base, "inc"), src = p::join(base, "main.slang"), nested = p::join(inc, "nested.slang"), leaf = p::join(inc, "leaf.slang"), sibling = p::join(inc, "sibling.slang"), shared = p::join(p::join(base, "search"), "shared.slang");
    JAGE_CHECK(p::create_directories(inc) && p::create_directories(p::join(base, "search")));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    auto program = [&](const char* a, const char* b, const char* c, const char* d) {
        write(src, "#include \"inc/nested.slang\"\n#include \"shared.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kLeaf, kShared, kNested, kSibling); }\n");
        write(nested, std::string("import sibling;\n#include \"leaf.slang\"\nstatic const float kNested = ") + c + ";\n");
        write(leaf, std::string("static const float kLeaf = ") + a + ";\n");
        write(shared, std::string("static const float kShared = ") + b + ";\n");
        write(sibling, std::string("public static const float kSibling = ") + d + ";\n");
    };
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = src;
        req.search_paths.push_back(p::join(base, "search"));
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    program("0.25", "0.5", "0.75", "1.0");
    const sh::CompileResult first = compile_it();
    JAGE_CHECK(first.ok && !first.from_cache);
    const sh::CompileResult again = compile_it();
    JAGE_CHECK(again.ok && again.from_cache && again.key == first.key && again.code == first.code);
    // the leaf, the search path file, the nested include, the module the nested include imports from its own folder
    const char* changes[4][4] = {{"0.125", "0.5", "0.75", "1.0"}, {"0.25", "0.375", "0.75", "1.0"}, {"0.25", "0.5", "0.875", "1.0"}, {"0.25", "0.5", "0.75", "0.625"}};
    for (const auto& c : changes) {
        program(c[0], c[1], c[2], c[3]);
        const sh::CompileResult changed = compile_it();
        JAGE_CHECK(changed.ok && !changed.from_cache && changed.key != first.key && changed.code != first.code);
    }
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(compile, material_stages_share_one_source_walk_and_see_changes_between_groups) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-stage-scans", false);
    const auto& base = dir.path();
    const auto search = p::join(base, "search");
    JAGE_CHECK(p::create_directories(search));
    sh::set_cache_directory(p::join(base, "cache"));
    sh::CompileRequest vs;
    vs.source_path = p::join(base, "main.slang");
    vs.search_paths = {base, search};
    vs.entry = "vsMain";
    vs.stage = sh::Stage::Vertex;
    vs.target = sh::Target::Spirv;
    auto fs = vs;
    fs.entry = "fsMain";
    fs.stage = sh::Stage::Fragment;
    auto other = fs;
    other.defines = {"OTHER=1"};
    const sh::CompileRequest group[] = {vs, fs, other};
    JAGE_CHECK(p::write_text(vs.source_path, R"(#include "shared.slang"
[shader("vertex")] float4 vsMain(float4 v : POSITION) : SV_Position { return v * kShared; }
[shader("fragment")] float4 fsMain() : SV_Target { return float4(kShared, 0, 0, 1); }
)"));
    const auto inc = p::join(search, "shared.slang");
    JAGE_CHECK(p::write_text(inc, "static const float kShared = 0.25;\n"));
    const auto run = [&] { return sh::compile_stages(group); };
    const auto cold = run();
    jage::core::reset();
    const auto warm = run();
    std::size_t walks = 0;
    for (const auto profile_snapshot = jage::core::capture(); const auto& z : profile_snapshot.zones) if (z.name == "shader-source-scan") ++walks;
    std::printf("    three disk hits: %zu source scans\n", walks);
    JAGE_CHECK(walks == 1);
    JAGE_CHECK(warm[0].key != warm[1].key && warm[1].key != warm[2].key);
    for (std::size_t i = 0; i < warm.size(); ++i) {
        const auto serial = sh::compile(group[i]);
        JAGE_CHECK(cold[i].ok && warm[i].ok && warm[i].from_cache && serial.ok);
        JAGE_CHECK(cold[i].key == warm[i].key && serial.key == warm[i].key && cold[i].code == warm[i].code && warm[i].code == serial.code);
    }
    JAGE_CHECK(p::write_text(inc, "static const float kShared = 0.75;\n"));
    const auto edited = run();
    JAGE_CHECK(p::write_text(p::join(base, "shared.slang"), "static const float kShared = 0.50;\n"));
    const auto earlier = run();
    for (std::size_t i = 0; i < warm.size(); ++i)
        JAGE_CHECK(edited[i].ok && earlier[i].ok && edited[i].key != warm[i].key && earlier[i].key != edited[i].key);
    auto missing = fs;
    missing.source_path = p::join(base, "missing.slang");
    auto different = fs;
    different.source_path = p::join(base, "other.slang");
    JAGE_CHECK(p::write_text(different.source_path, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return 1; }\n"));
    const sh::CompileRequest mixed[] = {fs, missing, different};
    const auto separate = sh::compile_stages(mixed);
    JAGE_CHECK(separate[0].ok && !separate[1].ok && separate[2].ok && separate[2].key != separate[0].key);
}

JAGE_TEST(compile, repeated_import_and_include_paths_are_read_once_per_key_walk) {
    const jage::test::TempDir dir("shader-repeat", false);
    const auto& base = dir.path();
    JAGE_CHECK(p::create_directories(base));
    const auto shared = dir.child("shared.slang");
    const auto leaf = dir.child("leaf.slang");
    sh::CompileRequest req;
    req.source_path = dir.child("main.slang");
    req.search_paths = {base, base};
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    JAGE_CHECK(p::write_text(req.source_path, "import leaf;\n#include \"shared.slang\"\n#include <shared.slang>\n"));
    JAGE_CHECK(p::write_text(shared, "static const float kShared = 1;\n"));
    JAGE_CHECK(p::write_text(leaf, "public static const float kLeaf = 2;\n"));
    sh::KeyInputs first, single, changed;
    std::string error;
    jage::core::reset();
    JAGE_CHECK(sh::key_inputs(req, first, error));
    std::size_t reads = 0;
    for (const auto profile_snapshot = jage::core::capture(); const auto& z : profile_snapshot.zones) if (z.name == "file.read") ++reads;
    std::printf("    three distinct files: %zu reads\n", reads);
    JAGE_CHECK(reads <= 3);
    req.search_paths.pop_back();
    JAGE_CHECK(sh::key_inputs(req, single, error) && single.key != first.key);
    req.search_paths.push_back(base);
    JAGE_CHECK(p::write_text(leaf, "public static const float kLeaf = 33;\n"));
    JAGE_CHECK(sh::key_inputs(req, changed, error) && changed.key != first.key);
    JAGE_CHECK(p::write_text(dir.child("leaf.slang-module"), "forbidden"));
    JAGE_CHECK(!sh::key_inputs(req, changed, error) && error.find("precompiled form") != std::string::npos);
}

#if !defined(_WIN32)
JAGE_TEST(compile, dxil_without_dxc_is_refused_with_its_reason_and_its_key_names_the_release) {
    const char* set = std::getenv("JAGE_DXC_DIR");
    const std::string before = set ? set : "";
    const jage::test::TempDir empty("shader-no-dxc", false);
    JAGE_CHECK(p::set_env("JAGE_DXC_DIR", empty.path()));
    std::string why;
    JAGE_CHECK(sh::dxc_directory().empty() && !sh::target_compiles(sh::Target::Dxil, why));
    JAGE_CHECK(why.find("DXC " + std::string(sh::dxc_version())) != std::string::npos);
    JAGE_CHECK(sh::target_compiles(sh::Target::Spirv, why) && why.empty());
    // an installed engine asks for its part dxil, and says why it did not come
    jage::core::set_engine_part_provider({nullptr, [](std::string_view part, std::string& error) { error = "no network for " + std::string(part); return false; }});
    JAGE_CHECK(!sh::target_compiles(sh::Target::Dxil, why) && why == "no network for dxil");
    jage::core::set_engine_part_provider({});
    JAGE_CHECK(set ? p::set_env("JAGE_DXC_DIR", before) : p::unset_env("JAGE_DXC_DIR"));
    // the release is part of a dxil key and of no other
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    for (const sh::Target target : {sh::Target::Dxil, sh::Target::Spirv}) {
        req.target = target;
        sh::KeyInputs inputs;
        std::string error;
        JAGE_CHECK(sh::key_inputs(req, inputs, error));
        const bool named = std::any_of(inputs.inputs.begin(), inputs.inputs.end(), [](const sh::KeyInput& i) { return i.name == "dxc" && i.value == sh::dxc_version(); });
        JAGE_CHECK(named == (target == sh::Target::Dxil));
    }
}
#endif

namespace {
// The key the machines' caches hold for a one-file request, by the recipe it was first made with, from the version texts and defines the list names.
std::uint64_t key_of_the_caches(const sh::CompileRequest& req, const std::string& source, const sh::KeyInputs& listed) {
    using jage::core::fnv1a64;
    using jage::core::hash_combine;
    const auto value = [&](std::string_view name) {
        for (const sh::KeyInput& i : listed.inputs) if (i.name == name) return i.value;
        return std::string();
    };
    const sh::ProfileRules rules = sh::profile_rules(value("profile"));
    std::uint64_t key = hash_combine(hash_combine(fnv1a64(sh::slang_version()), fnv1a64("layout:column-major lines:debug-only")), fnv1a64(value("pipeline")));
    key = hash_combine(hash_combine(key, fnv1a64(source)), fnv1a64(req.entry));
    key = hash_combine(key, static_cast<std::uint64_t>(req.stage) * 131u + static_cast<std::uint64_t>(req.target) * 17u + 2u);
    key = hash_combine(key, static_cast<std::uint64_t>(rules.non_uniform_index) * 7u + static_cast<std::uint64_t>(rules.bindless_table) * 3u);
    for (const char* version : {"vulkan", "metal-fragment", "metal-via-spirv", "glsl-es", "glsl-es-indexed", "wgsl"})
        if (const std::string text = value(version); !text.empty()) key = hash_combine(key, fnv1a64(text));
    for (const sh::KeyInput& i : listed.inputs)
        if (i.name.starts_with("define ")) key = hash_combine(key, fnv1a64(i.name.substr(7) + "=" + i.value));
    return key;
}
}  // namespace

// Bug: the list of a dxil key's inputs named the DXC release and the key did not hold it, so a new DXC was answered with the old one's code.
JAGE_TEST(compile, a_dxil_key_holds_the_dxc_release_and_the_shader_model_and_every_other_key_stays) {
    const jage::test::TempDir dir("shader-dxc-key");
    const std::string source = "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }\n";
    sh::CompileRequest req;
    req.source_path = dir.child("main.slang");
    req.search_paths = {dir.path()};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    JAGE_CHECK(p::write_text(req.source_path, source));
    for (const sh::TargetInfo& target : sh::targets()) {
        req.target = target.target;
        sh::KeyInputs now, later;
        std::string error;
        JAGE_CHECK(sh::key_inputs(req, now, error) && sh::key_inputs(req, later, error, "9.99.9999"));
        const bool dxil = target.target == sh::Target::Dxil;
        const bool reversed = dxil || target.target == sh::Target::Hlsl || target.target == sh::Target::Spirv || target.target == sh::Target::Metal ||
                              target.target == sh::Target::MetalViaSpirv || target.target == sh::Target::Wgsl;
        JAGE_CHECK(target.camera_depth_reversed == reversed);
        const auto holds = [&](const sh::KeyInputs& k, std::string_view name, std::string_view value) { return std::ranges::any_of(k.inputs, [&](const sh::KeyInput& i) { return i.name == name && i.value == value; }); };
        JAGE_CHECK(holds(now, "define JAGE_REVERSED_CAMERA_DEPTH", reversed ? "1" : "0"));
        const bool own = now.key == key_of_the_caches(req, source, now);
        std::printf("    %-16s %s, another DXC %s, the caches' key %s\n", std::string(target.name).c_str(), sh::key_hex(now.key).c_str(), sh::key_hex(later.key).c_str(), own ? "stays" : "is another");
        JAGE_CHECK((later.key != now.key) == dxil && own == !(dxil || target.camera_depth_reversed));
        JAGE_CHECK(holds(now, "dxc", sh::dxc_version()) == dxil && holds(later, "dxc", "9.99.9999") == dxil && holds(now, "target row", target.camera_depth_reversed ? "SLANG_DXIL sm_6_6 000100 reversed-camera-depth" : "SLANG_DXIL sm_6_6 000100") == dxil);
    }
}

// Bug: Windows takes the DXC of its SDK, which no key names: with another library the cache went on with the DXIL of the one before.
JAGE_TEST(compile, dxil_another_dxc_library_made_is_not_taken_from_the_cache) {
    const jage::test::TempDir dir("shader-dxc-library");
    struct Restore {
        std::string cache = sh::cache_directory(), shipped = sh::shipped_directory(), library;
        bool had = p::get_env("JAGE_DXC_DIR", library);
        ~Restore() {
            sh::set_cache_directory(cache);
            sh::set_shipped_directory(shipped);
            JAGE_CHECK(had ? p::set_env("JAGE_DXC_DIR", library) : p::unset_env("JAGE_DXC_DIR"));
        }
    } restore;
    sh::CompileRequest req;
    req.source_path = dir.child("main.slang");
    req.search_paths = {dir.path()};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Dxil;
    JAGE_CHECK(p::write_text(req.source_path, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.125, 0.5, 0.75, 1.0); }\n"));
    sh::KeyInputs k;
    std::string error;
    JAGE_CHECK(sh::key_inputs(req, k, error));
    const std::string name = sh::key_hex(k.key) + ".bin";
    sh::set_cache_directory(dir.child("cache"));
    sh::set_shipped_directory(dir.child("shipped"));
    const auto answers = [&] { sh::CompileResult r; return sh::read_entry(k.key, r) && !r.code.empty(); };
#if !defined(_WIN32)
    // stand-in libraries: a lookup hashes them and loads none
#if defined(__APPLE__)
    const std::string file = "libdxcompiler.dylib";
#else
    const std::string file = "libdxcompiler.so";
#endif
    const std::string one = "one build of DXC";
    sh::CompileResult stored;
    stored.code = {'D', 'X', 'B', 'C'};
    std::vector<std::uint8_t> bytes = sh::compiled_entry(stored);
    const std::string made_by = file + " " + jage::core::sha256(std::string_view(one)).hex() + "\n";
    bytes.insert(bytes.end(), made_by.begin(), made_by.end());
    for (const std::uint32_t word : {static_cast<std::uint32_t>(made_by.size()), 0x43584456u})
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(word >> (8 * i)));
    for (const char* folder : {"cache", "shipped"}) {
        const std::string entry = p::join(dir.child(folder), name);
        JAGE_CHECK(p::create_directories(dir.child(folder)) && p::write_file(entry, bytes));
        JAGE_CHECK(p::write_text(dir.child(file), one) && p::set_env("JAGE_DXC_DIR", dir.path()) && answers());
        JAGE_CHECK(p::remove_file(p::join(dir.child("cache"), name)) && (std::string_view(folder) == "shipped" || p::write_file(entry, bytes)));
        JAGE_CHECK(p::write_text(dir.child(file), "another build of DXC, of another size") && !answers());
        JAGE_CHECK(p::create_directories(dir.child("none")) && p::set_env("JAGE_DXC_DIR", dir.child("none")) && answers());  // no library: nothing better to be had
        JAGE_CHECK(p::remove_file(p::join(dir.child("cache"), name)));
    }
    JAGE_CHECK(restore.had ? p::set_env("JAGE_DXC_DIR", restore.library) : p::unset_env("JAGE_DXC_DIR"));
#endif
    // the loaded library's own: what it compiled answers, and the same file with another library's hash does not
    std::string why;
    if (!sh::target_compiles(sh::Target::Dxil, why)) { std::printf("    no compile: %s\n", why.c_str()); return; }
    const sh::CompileResult made = sh::compile(req);
    std::vector<std::uint8_t> held;
    JAGE_CHECK(made.ok && !made.from_cache && made.key == k.key && answers() && p::read_file(p::join(dir.child("cache"), name), held));
    const std::vector<std::uint8_t> plain = sh::compiled_entry(made);
    JAGE_CHECK(held.size() > plain.size() + 8);
    if (held.size() <= plain.size() + 8) return;
    std::uint8_t& digit = held[held.size() - 10];  // the last of a hash, before the line end, the length and the mark
    digit = digit == '0' ? '1' : '0';
    JAGE_CHECK(p::write_file(p::join(dir.child("cache"), name), held) && !answers());
}

JAGE_TEST(compile, missing_shader_candidates_are_probed_without_read_attempts) {
    const jage::test::TempDir dir("shader-missing-probes", false);
    const auto& base = dir.path();
    const auto search = p::join(base, "search");
    JAGE_CHECK(p::create_directories(search));
    sh::CompileRequest req;
    req.source_path = p::join(base, "main.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    req.search_paths = {base, search};
    JAGE_CHECK(p::write_text(req.source_path, "#include \"shared.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return kShared; }\n"));
    JAGE_CHECK(p::write_text(p::join(search, "shared.slang"), "static const float kShared = 0.25;\n"));
    sh::KeyInputs inputs;
    std::string error;
    jage::core::reset();
    JAGE_CHECK(sh::key_inputs(req, inputs, error));
    std::size_t reads = 0;
    for (const auto profile_snapshot = jage::core::capture(); const auto& z : profile_snapshot.zones) if (z.name == "file.read") ++reads;
    std::printf("    one source and one include: %zu file reads\n", reads);
    JAGE_CHECK(reads <= 2);
    JAGE_CHECK(p::write_text(p::join(base, "shared.slang"), "static const float kShared = 0.75;\n"));
    sh::KeyInputs shadowed;
    JAGE_CHECK(sh::key_inputs(req, shadowed, error) && shadowed.key != inputs.key);
}

// A repeated request answers from memory while every file the key read or looked for stats the same; an edit and a file
// that appears earlier on the search path are both seen.
JAGE_TEST(compile, a_remembered_answer_follows_an_edit_of_the_same_size_and_a_new_shadowing_file) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_5("shader-remember", false);
    const std::string& base = base_tmp_5.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string src = p::join(base, "main.slang"), shared = p::join(p::join(base, "search"), "shared.slang"), shadow = p::join(base, "shared.slang");
    JAGE_CHECK(p::create_directories(p::join(base, "search")));
    JAGE_CHECK(p::write_text(src, "#include \"shared.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kShared, 0, 0, 1); }\n"));
    JAGE_CHECK(p::write_text(shared, "static const float kShared = 0.25;\n"));
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = src;
        req.search_paths.push_back(p::join(base, "search"));
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    // the first compiles, the second reads the cache and is remembered, the third answers from memory
    const sh::CompileResult first = compile_it(), again = compile_it();
    const std::uint64_t hits = sh::remembered_answers();
    const sh::CompileResult third = compile_it();
    JAGE_CHECK(first.ok && again.ok && third.ok && again.key == first.key && third.key == first.key && third.code == first.code && sh::remembered_answers() == hits + 1);
    JAGE_CHECK(p::write_text(shared, "static const float kShared = 0.75;\n"));
    const sh::CompileResult edited = compile_it();
    JAGE_CHECK(edited.ok && edited.key != first.key && sh::remembered_answers() == hits + 1);
    const sh::CompileResult edited_again = compile_it(), edited_third = compile_it();
    JAGE_CHECK(edited_again.key == edited.key && edited_third.key == edited.key && sh::remembered_answers() == hits + 2);
    JAGE_CHECK(p::write_text(shadow, "static const float kShared = 0.5;\n"));
    const sh::CompileResult shadowed = compile_it();
    JAGE_CHECK(shadowed.ok && shadowed.key != edited.key && shadowed.key != first.key && sh::remembered_answers() == hits + 2);
    JAGE_CHECK(p::remove_directory(base));
}

// A remembered answer checks content for unsettled files, so an equal-size same-stamp edit invalidates the memo.
JAGE_TEST(compile, a_remembered_answer_sees_a_same_size_same_stamp_edit_before_it_settles) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp("shader-remember-stamp", false);
    const std::string& base = base_tmp.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string src_file = p::join(base, "main.slang");
    const std::string shared = p::join(p::join(base, "search"), "shared.slang");
    JAGE_CHECK(p::create_directories(p::join(base, "search")));
    JAGE_CHECK(p::write_text(src_file, "#include \"shared.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kShared, 0, 0, 1); }\n"));
    JAGE_CHECK(p::write_text(shared, "static const float kShared = 0.25;\n"));
    const std::int64_t ahead = (p::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(shared, ahead));
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = src_file;
        req.search_paths.push_back(p::join(base, "search"));
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult first = compile_it(), again = compile_it();
    const std::uint64_t hits = sh::remembered_answers();
    const sh::CompileResult third = compile_it();
    JAGE_CHECK(first.ok && again.ok && third.ok && third.key == first.key && sh::remembered_answers() == hits + 1);
    JAGE_CHECK(p::write_text(shared, "static const float kShared = 0.75;\n") && p::set_modified_time(shared, ahead));
    const sh::CompileResult edited = compile_it();
    JAGE_CHECK(edited.ok && edited.key != first.key && sh::remembered_answers() == hits + 1);
    const std::int64_t back = (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(src_file, back) && p::set_modified_time(shared, back));
    const sh::CompileResult settled_first = compile_it(), settled_again = compile_it();
    const std::uint64_t hits_settled = sh::remembered_answers();
    const sh::CompileResult settled_third = compile_it();
    JAGE_CHECK(settled_first.ok && settled_again.ok && settled_third.ok && settled_third.key == edited.key && sh::remembered_answers() == hits_settled + 1);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: a trailing slash, "./", ".." or a backslash in a search path or in the source path hashed a module twice, so a device that spells a folder otherwise than the host asked for another key.
JAGE_TEST(compile, one_folder_spelled_several_ways_gives_one_key) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_6("shader-spelling", false);
    const std::string& base = base_tmp_6.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string lib = p::join(base, "lib");
    JAGE_CHECK(p::create_directories(lib));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    write(p::join(base, "main.slang"), "import outer;\nimport near;\n#include \"part.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kOuter, kNear, kPart, 1.0); }\n");
    write(p::join(lib, "outer.slang"), "import inner;\npublic static const float kOuter = kInner + 0.25;\n");
    write(p::join(lib, "inner.slang"), "public static const float kInner = 0.25;\n");
    write(p::join(lib, "part.slang"), "import part_inner;\nstatic const float kPart = kPartInner;\n");
    write(p::join(lib, "part_inner.slang"), "public static const float kPartInner = 0.125;\n");
    write(p::join(base, "near.slang"), "import near_inner;\npublic static const float kNear = kNearInner + 0.25;\n");
    write(p::join(base, "near_inner.slang"), "public static const float kNearInner = 0.5;\n");
    auto backslashes = [](std::string path) { for (char& c : path) if (c == '/') c = '\\'; return path; };
    auto compile_it = [&](const std::string& source, const std::string& search, bool debug) {
        sh::CompileRequest req;
        req.source_path = source;
        req.search_paths.push_back(search);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        req.debug_info = debug;
        return compile_file(req);
    };
    std::vector<std::pair<std::string, std::string>> spellings = {
        {p::join(base, "main.slang"), lib + "/"},                       // trailing slash
        {p::join(base, "main.slang"), p::join(base, "./lib")},         // "./" inside
        {p::join(base, "main.slang"), p::join(base, "x/../lib")},      // ".." inside
        {p::join(base, "main.slang"), backslashes(lib)},               // backslashes in the search path
        {base + "//main.slang", lib},                                  // doubled slash in the source path
        {p::join(base, "./main.slang"), lib},                          // "./" in the source path
    };
#if defined(_WIN32)
    spellings.emplace_back(backslashes(p::join(base, "main.slang")), lib);  // backslashes in the source path
#endif
    for (const bool debug : {false, true}) {
        const sh::CompileResult plain = compile_it(p::join(base, "main.slang"), lib, debug);
        JAGE_CHECK(plain.ok && !plain.from_cache);
        for (const auto& [source, search] : spellings) {
            const sh::CompileResult spelled = compile_it(source, search, debug);
            const bool same = spelled.ok && spelled.key == plain.key && spelled.from_cache;
            if (!same) std::printf("    %s with search path %s%s: ok %d, key %016llx, expected %016llx\n", source.c_str(), search.c_str(), debug ? " (debug)" : "", spelled.ok ? 1 : 0, static_cast<unsigned long long>(spelled.key), static_cast<unsigned long long>(plain.key));
            JAGE_CHECK(same);
        }
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: the platform library and JAGE_SHADER_LIBRARY spelled with a trailing slash hashed the modules of their folder twice.
JAGE_TEST(compile, the_platform_library_and_the_engine_library_spelled_with_a_slash_give_the_same_key) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_7("shader-libraries", false);
    const std::string& base = base_tmp_7.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string plat = p::join(base, "plat"), engine = p::join(base, "engine");
    JAGE_CHECK(p::create_directories(plat) && p::create_directories(engine));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    write(p::join(base, "main.slang"), "import pa;\nimport ea;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kPa, kEa, 0.0, 1.0); }\n");
    write(p::join(plat, "pa.slang"), "import pb;\npublic static const float kPa = kPb + 0.25;\n");
    write(p::join(plat, "pb.slang"), "public static const float kPb = 0.25;\n");
    write(p::join(engine, "ea.slang"), "import eb;\npublic static const float kEa = kEb + 0.25;\n");
    write(p::join(engine, "eb.slang"), "public static const float kEb = 0.5;\n");
    std::string saved;
    const bool had_env = p::get_env("JAGE_SHADER_LIBRARY", saved);
    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", engine));
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        req.profile = "spelling";
        return compile_file(req);
    };
    sh::set_platform_library("spelling", plat);
    const sh::CompileResult plain = compile_it();
    JAGE_CHECK(plain.ok && !plain.from_cache);
    sh::set_platform_library("spelling", plat + "/");
    const sh::CompileResult platform_slash = compile_it();
    sh::set_platform_library("spelling", plat);
    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", engine + "/"));
    const sh::CompileResult engine_slash = compile_it();
    sh::set_platform_library("spelling", {});
    if (had_env) JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", saved));
    else JAGE_CHECK(p::unset_env("JAGE_SHADER_LIBRARY"));
    JAGE_CHECK(platform_slash.ok && platform_slash.key == plain.key && platform_slash.from_cache);
    JAGE_CHECK(engine_slash.ok && engine_slash.key == plain.key && engine_slash.from_cache);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: an import was deduplicated by its name alone, so the module of that name beside an included file never entered the key.
JAGE_TEST(compile, a_module_beside_an_included_file_enters_the_key_although_another_one_of_that_name_was_imported) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_8("shader-beside", false);
    const std::string& base = base_tmp_8.path();
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string inc = p::join(base, "inc"), search = p::join(base, "search"), beside = p::join(inc, "util.slang");
    JAGE_CHECK(p::create_directories(inc) && p::create_directories(search));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    write(p::join(base, "main.slang"), "#include \"inc/part.slang\"\nimport util;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kUtil, kPart, 0.0, 1.0); }\n");
    write(p::join(inc, "part.slang"), "import util;\nstatic const float kPart = kUtil;\n");
    write(p::join(search, "util.slang"), "public static const float kUtil = 0.5;\n");
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.search_paths.push_back(search);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    write(beside, "public static const float kUtil = 0.75;\n");
    const sh::CompileResult first = compile_it();
    JAGE_CHECK(first.ok && !first.from_cache);
    write(beside, "public static const float kUtil = 0.875;\n");
    const sh::CompileResult changed = compile_it();
    JAGE_CHECK(changed.ok && !changed.from_cache && changed.key != first.key && changed.code != first.code);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: cached code named the folder it was compiled in, so one key had other bytes in every checkout.
JAGE_TEST(compile, the_same_source_in_another_folder_compiles_to_the_same_bytes) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_9("shader-paths", false);
    const std::string& base = base_tmp_9.path();
    auto compile_in = [&](const char* folder, sh::Target target, bool debug, const char* lib_name = "lib") {
        const std::string dir = p::join(base, folder), lib = p::join(dir, lib_name);
        JAGE_CHECK(p::create_directories(lib));
        JAGE_CHECK(p::write_text(p::join(dir, "main.slang"), "#include \"part.slang\"\nimport tint;\n[shader(\"fragment\")] float4 fsMain(float4 c : COLOR) : SV_Target { return shade(c) * kPart; }\n"));
        JAGE_CHECK(p::write_text(p::join(dir, "part.slang"), "static const float kPart = 0.5;\n"));
        JAGE_CHECK(p::write_text(p::join(lib, "tint.slang"), "public float4 shade(float4 c) { return c.bgra; }\n"));
        sh::set_cache_directory(p::join(dir, "cache"));
        sh::CompileRequest req;
        req.source_path = p::join(dir, "main.slang");
        req.search_paths.push_back(lib);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = target;
        req.debug_info = debug;
        return compile_file(req);
    };
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Hlsl}) {
        const sh::CompileResult a = compile_in("a", target, false), b = compile_in("another-folder", target, false);
        const std::string text(a.code.begin(), a.code.end());
        JAGE_CHECK(a.ok && b.ok && !a.from_cache && !b.from_cache && a.key == b.key && a.code == b.code);
        JAGE_CHECK(text.find("#line") == std::string::npos && text.find("jage-shader-paths-") == std::string::npos);
        const sh::CompileResult da = compile_in("a", target, true), db = compile_in("another-folder", target, true);
        const std::string debug_text(da.code.begin(), da.code.end());
        JAGE_CHECK(da.ok && db.ok && da.key != db.key && da.key != a.key && debug_text.find("#line") != std::string::npos);
        const sh::CompileResult dl = compile_in("a", target, true, "lib-elsewhere");
        JAGE_CHECK(dl.ok && !dl.from_cache && dl.key != da.key);
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: the main module was loaded by its name, so a file of that name in the working directory or in an earlier search folder was compiled in place of the keyed source.
JAGE_TEST(compile, the_source_that_is_keyed_is_the_source_that_is_compiled) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_10("shader-main-decoy", false);
    const std::string& base = base_tmp_10.path();
    const std::string real = p::join(base, "real"), decoy = p::join(base, "decoy");
    JAGE_CHECK(p::create_directories(real) && p::create_directories(decoy));
    JAGE_CHECK(p::write_text(p::join(real, "main.slang"), "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.25, 0.0, 0.0, 1.0); }\n"));
    JAGE_CHECK(p::write_text(p::join(decoy, "main.slang"), "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.75, 0.0, 0.0, 1.0); }\n"));
    auto compile_it = [&](const std::string& source, const std::vector<std::string>& search, const char* cache) {
        sh::set_cache_directory(p::join(base, cache));  // one cache per compile: a shared one would answer every later compile with the first result
        sh::CompileRequest req;
        req.source_path = source;
        req.search_paths = search;
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult plain = compile_it(p::join(real, "main.slang"), {}, "cache-plain");
    const sh::CompileResult decoy_only = compile_it(p::join(decoy, "main.slang"), {}, "cache-decoy");
    JAGE_CHECK(plain.ok && decoy_only.ok && !plain.from_cache && !decoy_only.from_cache && plain.key != decoy_only.key && plain.code != decoy_only.code);
    const sh::CompileResult by_search = compile_it(p::join(real, "main.slang"), {decoy}, "cache-search");
    JAGE_CHECK(by_search.ok && !by_search.from_cache && by_search.key == plain.key && by_search.code == plain.code);
    const std::string cwd = p::current_directory();
    JAGE_CHECK(change_directory(decoy));
    const sh::CompileResult by_cwd = compile_it(p::join(real, "main.slang"), {}, "cache-cwd");
    JAGE_CHECK(change_directory(cwd));
    JAGE_CHECK(by_cwd.ok && !by_cwd.from_cache && by_cwd.key == plain.key && by_cwd.code == plain.code);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: Slang reads <name>.slang-module first, then <name>.slang, the name with _ as -, and <name>.slang.md; the key knew <name>.slang only.
JAGE_TEST(compile, a_module_file_slang_reads_in_another_form_enters_the_key_or_is_refused) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_11("shader-module-forms", false);
    const std::string& base = base_tmp_11.path();
    const std::string lib = p::join(base, "lib");
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(lib));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    write(p::join(base, "main.slang"), "import tint_color;\nimport notes;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, kNotes, 0.0, 1.0); }\n");
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.search_paths.push_back(lib);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    auto program = [&](const char* tint, const char* notes) {
        write(p::join(lib, "tint-color.slang"), std::string("public static const float kTint = ") + tint + ";\n");  // `import tint_color` reads this file
        write(p::join(lib, "notes.slang.md"), std::string("# Notes\n\n```slang\npublic static const float kNotes = ") + notes + ";\n```\n");
    };
    program("0.25", "0.5");
    const sh::CompileResult first = compile_it();
    if (!first.ok) std::printf("    %s\n", first.diagnostics.c_str());
    JAGE_CHECK(first.ok && !first.from_cache);
    program("0.125", "0.5");
    const sh::CompileResult hyphen = compile_it();
    JAGE_CHECK(hyphen.ok && !hyphen.from_cache && hyphen.key != first.key && hyphen.code != first.code);
    program("0.25", "0.375");
    const sh::CompileResult literate = compile_it();
    JAGE_CHECK(literate.ok && !literate.from_cache && literate.key != first.key && literate.key != hyphen.key && literate.code != first.code);
    // a precompiled module hides the modules it imports from the key: Slang reads it before any source, so the compile is refused and names the file
    program("0.25", "0.5");
    for (const char* binary : {"tint-color.slang-module", "notes.slang-module"}) {
        write(p::join(lib, binary), "not a module");
        const sh::CompileResult refused = compile_it();
        JAGE_CHECK(!refused.ok && refused.diagnostics.find(binary) != std::string::npos && !refused.from_cache);
        JAGE_CHECK(p::remove_file(p::join(lib, binary)));
    }
    const sh::CompileResult restored = compile_it();
    JAGE_CHECK(restored.ok && restored.from_cache && restored.key == first.key && restored.code == first.code);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: #include <...>, import "path" and __include were read by Slang and not keyed, and declares_entry ignored the angle form.
JAGE_TEST(compile, an_angle_include_a_path_import_and_a_module_include_enter_the_key) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_12("shader-include-forms", false);
    const std::string& base = base_tmp_12.path();
    const std::string inc = p::join(base, "inc"), search = p::join(base, "search"), sub = p::join(base, "sub"), extra = p::join(search, "extra");
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(inc) && p::create_directories(sub) && p::create_directories(extra));
    auto write = [&](const std::string& path, const std::string& text) { JAGE_CHECK(p::write_text(path, text)); };
    write(p::join(base, "main.slang"), "#include \"inc/part.slang\"\nimport \"sub/lib.slang\";\nimport \"extra/helper.slang\";\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kPart, kLib, kHelper, 1.0); }\n");
    write(p::join(inc, "part.slang"), "#include <shared.slang>\nstatic const float kPart = kShared;\n");
    write(p::join(inc, "shared.slang"), "static const float kShared = 0.875;\n");  // beside the including file: an angle include never looks there
    auto program = [&](const char* shared, const char* lib, const char* helper) {
        write(p::join(search, "shared.slang"), std::string("static const float kShared = ") + shared + ";\n");
        write(p::join(sub, "lib.slang"), std::string("public static const float kLib = ") + lib + ";\n");
        write(p::join(extra, "helper.slang"), std::string("public static const float kHelper = ") + helper + ";\n");
    };
    auto compile_it = [&] {
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.search_paths.push_back(search);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    program("0.25", "0.5", "0.75");
    const sh::CompileResult first = compile_it();
    if (!first.ok) std::printf("    %s\n", first.diagnostics.c_str());
    JAGE_CHECK(first.ok && !first.from_cache);
    // the angle include of a search folder file, the path import beside the importing file, the path import through a search folder
    const char* changes[3][3] = {{"0.125", "0.5", "0.75"}, {"0.25", "0.375", "0.75"}, {"0.25", "0.5", "0.625"}};
    for (const auto& c : changes) {
        program(c[0], c[1], c[2]);
        const sh::CompileResult changed = compile_it();
        JAGE_CHECK(changed.ok && !changed.from_cache && changed.key != first.key && changed.code != first.code);
    }
    program("0.25", "0.5", "0.75");
    write(p::join(inc, "shared.slang"), "static const float kShared = 0.0625;\n");  // Slang does not read it: the key stays
    const sh::CompileResult same = compile_it();
    JAGE_CHECK(same.ok && same.from_cache && same.key == first.key && same.code == first.code);
    // a file of the module, named by __include, is looked up like an import
    auto compile_module = [&](const char* value) {
        write(p::join(base, "module_main.slang"), "module module_main;\n__include \"module_part\";\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kModulePart, 0.0, 0.0, 1.0); }\n");
        write(p::join(base, "module_part.slang"), std::string("implementing module_main;\nstatic const float kModulePart = ") + value + ";\n");
        sh::CompileRequest req;
        req.source_path = p::join(base, "module_main.slang");
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult module_first = compile_module("0.25");
    if (!module_first.ok) std::printf("    %s\n", module_first.diagnostics.c_str());
    const sh::CompileResult module_changed = compile_module("0.5");
    JAGE_CHECK(module_first.ok && module_changed.ok && !module_changed.from_cache && module_changed.key != module_first.key && module_changed.code != module_first.code);
    // an import after the word "import" in a comment, one written with a tab and one split over two lines are each found
    auto compile_comment = [&](const char* tint, const char* tint_two, const char* tint_three) {
        write(p::join(base, "comment_main.slang"), "// import the tint from the library\nimport tint;\nimport\ttint_two;\nimport\n    tint_three;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, kTintTwo, kTintThree, 1.0); }\n");
        write(p::join(search, "tint.slang"), std::string("public static const float kTint = ") + tint + ";\n");
        write(p::join(search, "tint_two.slang"), std::string("public static const float kTintTwo = ") + tint_two + ";\n");
        write(p::join(search, "tint_three.slang"), std::string("public static const float kTintThree = ") + tint_three + ";\n");
        sh::CompileRequest req;
        req.source_path = p::join(base, "comment_main.slang");
        req.search_paths.push_back(search);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult comment_first = compile_comment("0.25", "0.5", "0.75");
    if (!comment_first.ok) std::printf("    %s\n", comment_first.diagnostics.c_str());
    JAGE_CHECK(comment_first.ok && !comment_first.from_cache);
    const char* tints[3][3] = {{"0.125", "0.5", "0.75"}, {"0.25", "0.375", "0.75"}, {"0.25", "0.5", "0.625"}};  // only the module after the comment, only the one with a tab, only the one over two lines
    for (const auto& t : tints) {
        const sh::CompileResult changed = compile_comment(t[0], t[1], t[2]);
        JAGE_CHECK(changed.ok && !changed.from_cache && changed.key != comment_first.key && changed.code != comment_first.code);
    }
    // an entry declared in a file that is included with angle brackets, and one in a file of the module, is declared
    write(p::join(search, "entry_only.slang"), "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.5, 0.5, 0.5, 1.0); }\n");
    write(p::join(base, "angle_entry.slang"), "#include <entry_only.slang>\n");
    write(p::join(base, "part_entry.slang"), "implementing part_entry_main;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }\n");
    write(p::join(base, "part_entry_main.slang"), "module part_entry_main;\n__include \"part_entry\";\n");
    for (const char* file : {"angle_entry.slang", "part_entry_main.slang"}) {
        sh::CompileRequest req;
        req.source_path = p::join(base, file);
        req.search_paths.push_back(search);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        const sh::CompileResult entry = compile_file(req);
        if (!entry.ok) std::printf("    %s\n", entry.diagnostics.c_str());
        JAGE_CHECK(entry.ok);
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: a macro in the module name hid the module from the key scan, and the compile returned the stale entry after an edit of the module.
JAGE_TEST(compile, an_import_named_through_a_macro_fails_the_compile_naming_the_file) {
    check_unhashed_form("macro", "#define MOD tint\nimport MOD;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, 0.0, 0.0, 1.0); }\n",
                        {{"lib/tint.slang", "public static const float kTint = 0.25;\n"}}, "tint.slang");
}

// Bug: a comment between `#include`, `__include` or `import` and the path, or inside the brackets of an angle include, hid the file from the key scan, and an edit of it returned the stale entry.
JAGE_TEST(compile, a_comment_between_a_directive_and_its_path_does_not_hide_the_file) {
    const std::string entry = "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, 0.0, 0.0, 1.0); }\n";
    check_key_follows("import-block", "import /* the tint */ tint;\n" + entry, "lib/tint.slang", "public ");
    check_key_follows("import-line", "import // the tint\n    tint;\n" + entry, "lib/tint.slang", "public ");
    check_key_follows("import-after", "import tint /* the tint */;\n" + entry, "lib/tint.slang", "public ");
    check_key_follows("import-path", "import /* the tint */ \"lib/tint.slang\";\n" + entry, "lib/tint.slang", "public ");
    check_key_follows("include-block", "#include /* the part */ \"part.slang\"\n" + entry, "part.slang", "");
    check_key_follows("include-split", "#include /* the\n part */ \"part.slang\"\n" + entry, "part.slang", "");
    check_key_follows("module", "module comment_main;\n__include /* the part */ \"part\";\n" + entry, "part.slang", "implementing comment_main;\n");
    check_key_follows("angle-before", "#include < /* the part */ part.slang>\n" + entry, "lib/part.slang", "");
    check_key_follows("angle-after", "#include <part.slang /* the part */>\n" + entry, "lib/part.slang", "");
    check_key_follows("angle-split", "#include <part.slang /* the\n part */>\n" + entry, "lib/part.slang", "");
    // the word in a line comment before a block comment that never closes ends no search for the next declaration
    check_key_follows("word-then-open-block", "// modules we import /* see the notes\nimport tint;\n" + entry, "lib/tint.slang", "public ");
    check_key_follows("word-then-open-block-include", "module open_main;\n// files we __include /* see the notes\n__include \"part\";\n" + entry, "part.slang", "implementing open_main;\n");
}

// Bug: an include whose file name follows a backslash and a line break hid the file from the key scan.
JAGE_TEST(compile, an_include_continued_with_a_backslash_fails_the_compile_naming_the_file) {
    check_unhashed_form("continued", "#include \\\n\"part.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kPart, 0.0, 0.0, 1.0); }\n",
                        {{"part.slang", "static const float kPart = 0.25;\n"}}, "part.slang");
}

// Bug: the uniformity compile reads a module through a macro the key scan does not follow, and the finding it makes was stored with the entry under a key that does not cover the module.
JAGE_TEST(compile, a_file_only_the_uniformity_compile_reads_fails_the_compile_naming_the_file) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_13("shader-unhashed-uniformity", false);
    const std::string& base = base_tmp_13.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(p::join(base, "lib")));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"),
                             "import bindless;\nstruct Push { uint base; uint sampler; uint pad0; uint pad1; };\nConstantBuffer<Push> gPush;\nstruct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };\n"
                             "#if !JAGE_BINDLESS_NATIVE_HANDLES\n#define MOD pick\nimport MOD;\n#else\nuint pick_texture(uint base, float4 position) { return base; }\n#endif\n"
                             "[shader(\"fragment\")] float4 fsMain(VSOut i) : SV_Target { return sample_bindless(pick_texture(gPush.base, i.position), gPush.sampler, i.uv); }\n"));
    JAGE_CHECK(p::write_text(p::join(base, "lib/pick.slang"), "public uint pick_texture(uint base, float4 position) { return base; }\n"));
    sh::CompileRequest req;
    req.source_path = p::join(base, "main.slang");
    req.search_paths = {p::join(base, "lib"), p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;  // the main compile has native handles and skips the module, the SPIR-V uniformity compile reads it
    req.profile = "low";
    for (int round = 0; round < 2; ++round) {
        const sh::CompileResult r = compile_file(req);
        if (r.ok || r.diagnostics.find("pick.slang") == std::string::npos) std::printf("    uniformity: ok %d, %s\n", r.ok ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(!r.ok && !r.from_cache && r.diagnostics.find("pick.slang") != std::string::npos);
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: Slang loaded a module of its standard module folder from beside its library, and the check reported that file as one the key did not hash. No standard module loads now: the import is Slang's own "cannot open file".
JAGE_TEST(compile, a_standard_module_does_not_load_and_is_no_file_the_key_missed) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_14("shader-standard-module", false);
    const std::string& base = base_tmp_14.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(base));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"), "import slang.numerics.__builtin;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.0, 0.0, 0.0, 1.0); }\n"));
    sh::CompileRequest req;
    req.source_path = p::join(base, "main.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    const sh::CompileResult r = compile_file(req);
    if (r.ok || r.diagnostics.find("did not hash") != std::string::npos || r.diagnostics.find("cannot open file") == std::string::npos) std::printf("    standard module: ok %d, %s\n", r.ok ? 1 : 0, r.diagnostics.c_str());
    JAGE_CHECK(!r.ok && !r.from_cache && r.diagnostics.find("cannot open file") != std::string::npos && r.diagnostics.find("did not hash") == std::string::npos);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: `import slang.numerics.differentiable;` ended the process with std::terminate inside Slang's module deserialiser, which the catch-all of the boundary cannot hold. Slang writes the suffix of a precompiled module itself, so the session file system hands none to Slang and no spelling gets past it.
JAGE_TEST(compile, a_standard_module_that_ends_the_process_fails_the_compile_with_a_diagnostic) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_15("shader-aborting-module", false);
    const std::string& base = base_tmp_15.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(p::join(base, "slang/numerics")));
    auto compile_it = [&](const std::string& import_line) {
        JAGE_CHECK(p::write_text(p::join(base, "main.slang"), import_line + "\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, 0.0, 0.0, 1.0); }\n"));
        sh::CompileRequest req;
        req.source_path = p::join(base, "main.slang");
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    // the spellings, and a macro in the name, which no text scan reads: Slang's own "cannot open file"
    for (const char* import_line : {"import slang.numerics.differentiable;", "import \"slang/numerics/differentiable\";", "import slang . numerics . Differentiable;", "#define PART differentiable\nimport slang.numerics.PART;"}) {
        const sh::CompileResult r = compile_it(import_line);
        if (r.ok || r.from_cache || r.diagnostics.find("cannot open file") == std::string::npos) std::printf("    %s: ok %d, %s\n", import_line, r.ok ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(!r.ok && !r.from_cache && r.diagnostics.find("cannot open file") != std::string::npos);
    }
    // the line is no import, so nothing is refused
    const sh::CompileResult commented = compile_it("// import slang.numerics.differentiable;\nstatic const float kTint = 0.25;");
    if (!commented.ok) std::printf("    commented line: %s\n", commented.diagnostics.c_str());
    JAGE_CHECK(commented.ok);
    // a file of that name in the folders Slang searches is loaded instead of the standard module
    JAGE_CHECK(p::write_text(p::join(base, "slang/numerics/differentiable.slang"), "public static const float kTint = 0.25;\n"));
    const sh::CompileResult own = compile_it("import slang.numerics.differentiable;");
    if (!own.ok) std::printf("    own file: %s\n", own.diagnostics.c_str());
    JAGE_CHECK(own.ok);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: a precompiled module named through a macro, which no text scan reads, went to Slang's deserialiser; the standard module that ends the process is one such file, and a copy of it under another name was the same.
JAGE_TEST(compile, a_precompiled_module_named_through_a_macro_is_not_handed_to_slang) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_16("shader-precompiled-macro", false);
    const std::string& base = base_tmp_16.path();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::create_directories(p::join(base, "lib")));
    JAGE_CHECK(p::write_text(p::join(base, "lib/blob.slang-module"), "any bytes: the file is never read\n"));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"), "#define MOD blob\nimport MOD;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.0, 0.0, 0.0, 1.0); }\n"));
    sh::CompileRequest req;
    req.source_path = p::join(base, "main.slang");
    req.search_paths.push_back(p::join(base, "lib"));
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    for (int round = 0; round < 2; ++round) {
        const sh::CompileResult r = compile_file(req);
        if (r.ok || r.from_cache || r.diagnostics.find("is not handed to Slang") == std::string::npos || r.diagnostics.find("blob.slang-module") == std::string::npos) std::printf("    precompiled module: ok %d, %s\n", r.ok ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(!r.ok && !r.from_cache && r.diagnostics.find("is not handed to Slang") != std::string::npos && r.diagnostics.find("blob.slang-module") != std::string::npos);
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: on D3D12 t0 and u0 reflected as the same storage buffer slot, so the root signature dropped the UAV (vfx csSimulate).
JAGE_TEST(compile, d3d12_read_and_read_write_buffers_reflect_distinct_slots) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_17("shader-uav", false);
    const std::string& dir = dir_tmp_17.path();
    sh::set_cache_directory(dir);
    sh::CompileRequest req;
    req.source_path = p::join(sh::engine_library_path(), "vfx/vfx_particles.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));  // as vfx/render.cpp compiles it
    req.entry = "csSimulate";
    req.stage = sh::Stage::Compute;
    for (const sh::Target target : {sh::Target::Hlsl, sh::Target::Spirv}) {
        req.target = target;
        const sh::CompileResult r = compile_file(req);
        JAGE_CHECK(r.ok);
        std::vector<std::uint32_t> slots;
        std::uint32_t tables = ~0u, state = ~0u;
        for (const auto& b : r.bindings) {
            if (b.kind != sh::BindingKind::StorageBuffer) continue;
            JAGE_CHECK(std::find(slots.begin(), slots.end(), b.slot) == slots.end());
            slots.push_back(b.slot);
            if (b.name == "gTables") tables = b.slot;
            if (b.name == "gState") state = b.slot;
        }
        JAGE_CHECK(tables != ~0u && state != ~0u);
        if (target == sh::Target::Hlsl) JAGE_CHECK(tables < sh::kDxilUavSlotOffset && state >= sh::kDxilUavSlotOffset);
    }
    JAGE_CHECK(p::remove_directory(dir));
}

#if JAGE_SHADER_COMPILER
// SPIRV-Cross's own message reaches the caller, also in a build without type information
JAGE_TEST(compile, a_module_spirv_cross_refuses_names_its_reason) {
    const std::vector<std::uint8_t> no_header(20, 0);
    std::string msl, why;
    JAGE_CHECK(!sh::spirv_to_metal(no_header, msl, why) && msl.empty());
    JAGE_CHECK(why == "SPIRV-Cross: Invalid SPIRV format.");
}

// An exception inside Slang's call sequence is a compile error naming the entry; nothing is cached for it.
JAGE_TEST(compile, a_slang_internal_error_is_a_diagnostic_not_a_crash) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_18("shader-ice", false);
    const std::string& dir = dir_tmp_18.path();
    sh::set_cache_directory(dir);
    sh::CompileRequest req;
    req.source_path = p::join(sh::engine_library_path(), "probe.slang");
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    sh::slang_boundary::throw_on_next_compile_for_test("simulated internal error");
    const sh::CompileResult r = compile_file(req);
    JAGE_CHECK(!r.ok && r.code.empty() && r.bindings.empty() && r.inputs.empty());
    JAGE_CHECK(r.diagnostics.find("shader compiler internal error in vsMain: simulated internal error") != std::string::npos);
    const sh::CompileResult again = compile_file(req);
    JAGE_CHECK(again.ok && !again.from_cache && again.inputs.size() == 3);
    JAGE_CHECK(p::remove_directory(dir));
}

// Bug: Slang read imports and includes from disk after the key scan had read them, so an edit between the two was compiled and cached under the key of the old text.
JAGE_TEST(compile, a_file_edited_between_the_key_and_the_compile_is_compiled_as_the_key_hashed_it) {
    const ScopedCacheDir restore_cache;
    struct Form {
        const char* tag;
        const char* main_text;
        const char* file;
    };
    const Form forms[] = {
        {"import", "import tint;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, 0.0, 0.0, 1.0); }\n", "lib/tint.slang"},
        {"include", "#include \"part.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, 0.0, 0.0, 1.0); }\n", "part.slang"},
    };
    const jage::test::TempDir base_tmp_19("shader-keyed-bytes", false);
    const std::string& base = base_tmp_19.path();
    for (const Form& f : forms) {
        const std::string dir = p::join(base, f.tag);
        const std::string file = p::join(dir, f.file);
        auto text_of = [](const char* value) { return std::string("public static const float kTint = ") + value + ";\n"; };
        auto compile_with = [&](const char* value, const char* cache, bool edit_in_between) {
            sh::set_cache_directory(p::join(dir, cache));  // one cache per compile: a shared one would answer every later compile with the first result
            JAGE_CHECK(p::create_directories(p::join(dir, "lib")));
            JAGE_CHECK(p::write_text(p::join(dir, "main.slang"), f.main_text));
            JAGE_CHECK(p::write_text(file, text_of(value)));
            if (edit_in_between) sh::slang_boundary::run_before_next_compile_for_test([&] { JAGE_CHECK(p::write_text(file, text_of("0.75"))); });
            sh::CompileRequest req;
            req.source_path = p::join(dir, "main.slang");
            req.search_paths.push_back(p::join(dir, "lib"));
            req.entry = "fsMain";
            req.stage = sh::Stage::Fragment;
            req.target = sh::Target::Spirv;
            return compile_file(req);
        };
        const sh::CompileResult old_text = compile_with("0.25", "cache-old", false);
        const sh::CompileResult new_text = compile_with("0.75", "cache-new", false);
        JAGE_CHECK(old_text.ok && new_text.ok && old_text.key != new_text.key && old_text.code != new_text.code);
        const sh::CompileResult edited = compile_with("0.25", "cache-edited", true);
        if (edited.code != old_text.code) std::printf("    %s: the compile read the edited file (key %s)\n", f.tag, edited.key == old_text.key ? "of the old text" : "differs");
        JAGE_CHECK(edited.ok && !edited.from_cache && edited.key == old_text.key && edited.code == old_text.code);
        JAGE_CHECK(p::remove_directory(dir));
    }
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: the session file system named every file by its normalized spelling and Slang named the main file by the OS's, so a main file with #pragma once that an include includes again was read twice when its path was relative.
JAGE_TEST(compile, a_main_file_that_is_included_again_is_one_file_whatever_the_spelling_of_its_path) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp_20("shader-main-identity", false);
    const std::string& base = base_tmp_20.path();
    JAGE_CHECK(p::create_directories(base));
    JAGE_CHECK(p::write_text(p::join(base, "main.slang"), "#pragma once\n#include \"a.slang\"\nstatic const float kTint = 0.25;\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kTint, kA, 0.0, 1.0); }\n"));
    JAGE_CHECK(p::write_text(p::join(base, "a.slang"), "#include \"main.slang\"\nstatic const float kA = 1.0;\n"));
    auto compile_it = [&](const std::string& source, const char* cache) {
        sh::set_cache_directory(p::join(base, cache));
        sh::CompileRequest req;
        req.source_path = source;
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    const sh::CompileResult absolute = compile_it(p::join(base, "main.slang"), "cache-absolute");
    JAGE_CHECK(absolute.ok && !absolute.from_cache);
    const std::string cwd = p::current_directory();
    JAGE_CHECK(change_directory(base));
    const sh::CompileResult relative = compile_it("main.slang", "cache-relative");
    JAGE_CHECK(change_directory(cwd));
    if (!relative.ok) std::printf("    relative source path: %s\n", relative.diagnostics.c_str());
    JAGE_CHECK(relative.ok && !relative.from_cache && relative.key == absolute.key && relative.code == absolute.code);
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: an absolute include, a ../ include and a link out of the folder read any file on disk, and the diagnostics quoted it.
JAGE_TEST(compile, an_include_outside_the_shader_roots_is_refused_and_no_byte_of_it_comes_back) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp("shader-roots", false);
    const std::string& base = base_tmp.path();
    const std::string project = p::join(base, "project"), outside = p::join(base, "outside");
    JAGE_CHECK(p::create_directories(p::join(project, "inc")) && p::create_directories(outside));
    const std::string secret = p::join(outside, "secret.slang");
    JAGE_CHECK(p::write_text(secret, "machine example.org login SECRET_LINE_ROOTS password hunter2\n"));
    JAGE_CHECK(p::write_text(p::join(project, "inc/part.slang"), "static const float kPart = 0.5;\n"));
    int round = 0;
    auto compile_text = [&](const std::string& head) {
        JAGE_CHECK(p::write_text(p::join(project, "main.slang"), head + "\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.25, 0.0, 0.0, 1.0); }\n"));
        sh::set_cache_directory(p::join(base, "cache" + std::to_string(round++)));
        sh::CompileRequest req;
        req.source_path = p::join(project, "main.slang");
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return compile_file(req);
    };
    auto refused = [&](const std::string& head, const std::string& as_written) {
        const sh::CompileResult r = compile_text(head);
        const bool ok = !r.ok && r.diagnostics.find("\"" + as_written + "\" is outside the shader roots") != std::string::npos && r.diagnostics.find("SECRET_LINE_ROOTS") == std::string::npos && r.diagnostics.find("hunter2") == std::string::npos;
        if (!ok) std::printf("    %s: ok %d, %s\n", head.c_str(), r.ok ? 1 : 0, r.diagnostics.c_str());
        return ok;
    };
    JAGE_CHECK(refused("#include \"" + secret + "\"", secret));
    JAGE_CHECK(refused("#include \"../outside/secret.slang\"", "../outside/secret.slang"));
    JAGE_CHECK(refused("#include <../outside/secret.slang>", "../outside/secret.slang"));
    JAGE_CHECK(refused("import \"../outside/secret.slang\";", "../outside/secret.slang"));
    JAGE_CHECK(refused("__include \"../outside/secret\";", "../outside/secret"));
    // a file outside that does not exist reads the same: no answer tells whether a path exists
    JAGE_CHECK(refused("#include \"../outside/missing.slang\"", "../outside/missing.slang"));
    // a name built by a macro passes the text scan; Slang's own file system finds nothing outside
    const sh::CompileResult macro = compile_text("#define SECRET \"" + secret + "\"\n#include SECRET");
    if (macro.ok || macro.diagnostics.find("SECRET_LINE_ROOTS") != std::string::npos) std::printf("    macro include: ok %d, %s\n", macro.ok ? 1 : 0, macro.diagnostics.c_str());
    JAGE_CHECK(!macro.ok && macro.diagnostics.find("SECRET_LINE_ROOTS") == std::string::npos && macro.diagnostics.find("hunter2") == std::string::npos);
    // a folder link (a junction on Windows) inside the project to the outside folder
    JAGE_CHECK(p::create_directory_link(outside, p::join(project, "linked")));
    JAGE_CHECK(refused("#include \"linked/secret.slang\"", "linked/secret.slang"));
    JAGE_CHECK(refused("#include \"linked/missing.slang\"", "linked/missing.slang"));
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(secret.c_str(), p::join(project, "inc/alias.slang").c_str()) == 0);
    JAGE_CHECK(refused("#include \"inc/alias.slang\"", "inc/alias.slang"));
    JAGE_CHECK(::symlink(p::join(outside, "nothing.slang").c_str(), p::join(project, "inc/dangling.slang").c_str()) == 0);
    JAGE_CHECK(refused("#include \"inc/dangling.slang\"", "inc/dangling.slang"));
#endif
    // an include below the roots still compiles
    const sh::CompileResult inside = compile_text("#include \"inc/part.slang\"\nstatic const float kUse = kPart;");
    if (!inside.ok) std::printf("    inside: %s\n", inside.diagnostics.c_str());
    JAGE_CHECK(inside.ok);
    JAGE_CHECK(p::remove_link(p::join(project, "linked")));
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: a compile read its main source wherever it lay and made that file's folder a root, so data that names a shader named any file.
JAGE_TEST(compile, a_source_outside_the_shader_roots_is_refused_by_its_name_alone) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp("shader-source-roots", false);
    const std::string& base = base_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(base, "outside")));
    const std::string secret = p::join(base, "outside/secret.slang");
    JAGE_CHECK(p::write_text(secret, "x=$(y)\nmachine example.org login SECRET_LINE_SOURCE password hunter2\n"));
    sh::set_cache_directory(p::join(base, "cache"));
    std::string texts[2];
    for (int i = 0; i < 2; ++i) {
        sh::CompileRequest req;
        req.source_path = p::join(base, i == 0 ? "outside/secret.slang" : "outside/missing.slang");
        req.entry = "$";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        const sh::CompileResult r = sh::compile(req);
        texts[i] = r.diagnostics;
        const std::string name = i == 0 ? "secret.slang" : "missing.slang";
        const bool ok = !r.ok && r.diagnostics.find("shader \"" + name + "\" is outside the shader roots") != std::string::npos && r.diagnostics.find("SECRET_LINE_SOURCE") == std::string::npos && r.diagnostics.find(base) == std::string::npos;
        if (!ok) std::printf("    %s: ok %d, %s\n", name.c_str(), r.ok ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(ok);
    }
    // the same text but for the name: nothing tells whether the file exists
    const std::size_t at = texts[0].find("secret.slang");
    JAGE_CHECK(at != std::string::npos && texts[0].substr(0, at) + "missing.slang" + texts[0].substr(at + 12) == texts[1]);
    JAGE_CHECK(p::remove_directory(base));
}

// The project is a root while it is set: a sibling folder's include below it compiles, one above it is refused; unset, both are refused.
JAGE_TEST(compile, the_project_is_a_shader_root_only_while_it_is_set) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir base_tmp("shader-project-root", false);
    const std::string& base = base_tmp.path();
    const std::string proj = p::join(base, "proj");
    JAGE_CHECK(p::create_directories(p::join(proj, "shaders/post")) && p::create_directories(p::join(proj, "shaders/common")));
    JAGE_CHECK(p::write_text(p::join(proj, "shaders/common/b.slang"), "static const float kB = 0.5;\n"));
    JAGE_CHECK(p::write_text(p::join(base, "up.slang"), "static const float kB = 0.25;\n"));
    const std::string entry = "\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kB, 0.0, 0.0, 1.0); }\n";
    JAGE_CHECK(p::write_text(p::join(proj, "shaders/post/sibling.slang"), "#include \"../common/b.slang\"" + entry));
    JAGE_CHECK(p::write_text(p::join(proj, "shaders/post/above.slang"), "#include \"../../../up.slang\"" + entry));
    sh::set_cache_directory(p::join(base, "cache"));
    const std::string before = sh::project_root();
    auto request = [&](const char* file) {
        sh::CompileRequest req;
        req.source_path = p::join(proj, std::string("shaders/post/") + file);
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return req;
    };
    auto refused = [](const sh::CompileResult& r, const std::string& as_written, bool project) {
        const bool names_project = r.diagnostics.find("and the project") != std::string::npos;
        const bool ok = !r.ok && r.diagnostics.find("include \"" + as_written + "\" is outside the shader roots") != std::string::npos && names_project == project;
        if (!ok) std::printf("    %s: ok %d, %s\n", as_written.c_str(), r.ok ? 1 : 0, r.diagnostics.c_str());
        return ok;
    };
    sh::set_project_root(proj);
    const sh::CompileResult sibling = sh::compile(request("sibling.slang"));  // the project alone holds the source
    if (!sibling.ok) std::printf("    sibling: %s\n", sibling.diagnostics.c_str());
    JAGE_CHECK(sibling.ok);
    const sh::CompileResult named = compile_file(request("sibling.slang"));
    JAGE_CHECK(named.ok);
    JAGE_CHECK(refused(compile_file(request("above.slang")), "../../../up.slang", true));
    sh::set_project_root({});
    // the same request as `named`: a remembered answer of the project's compile does not stand in
    JAGE_CHECK(refused(compile_file(request("sibling.slang")), "../common/b.slang", false));
    JAGE_CHECK(refused(compile_file(request("above.slang")), "../../../up.slang", false));
    // shader-compile --project and shader-precompile --project set the root for the call alone, in process as jage mcp runs them
    const jage::core::Command* compile_command = jage::core::find_command("shader-compile");
    const jage::core::Command* precompile_command = jage::core::find_command("shader-precompile");
    JAGE_CHECK(compile_command != nullptr && precompile_command != nullptr);
    if (compile_command != nullptr && precompile_command != nullptr) {
        const std::string marker = p::join(base, "elsewhere"), sibling_file = p::join(proj, "shaders/post/sibling.slang"), requests = p::join(base, "requests.txt");
        sh::set_project_root(marker);
        const std::string_view with[] = {sibling_file, "--entry", "fsMain", "--stage", "fragment", "--target", "spirv", "--project", proj};
        const std::string_view without[] = {sibling_file, "--entry", "fsMain", "--stage", "fragment", "--target", "spirv"};
        JAGE_CHECK(jage::core::run_command(*compile_command, with) == 0 && sh::project_root() == marker);
        JAGE_CHECK(jage::core::run_command(*compile_command, without) == 1 && sh::project_root() == marker);
        JAGE_CHECK(p::write_text(requests, ""));
        const std::string_view precompile[] = {requests, "--project", proj};
        (void)jage::core::run_command(*precompile_command, precompile);
        if (sh::project_root() != marker) std::printf("    shader-precompile left the root at %s\n", sh::project_root().c_str());
        JAGE_CHECK(sh::project_root() == marker);
    }
    sh::set_project_root(before);
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(compile, a_library_link_keeps_the_source_and_search_folders_portable) {
    const jage::test::TempDir tmp("linked-library");
    const std::string library = sh::engine_library_path(), link = tmp.child("library");
    JAGE_CHECK(p::create_directory_link(library, link));
    sh::set_engine_library_path(link);
    const std::string line = "jage-shader-request:1\tlib:probe.slang\tvsMain\tvertex\tspirv\t\t0\t1\t\tlib:rhi;lib:.\ttest\t";
    sh::CompileRequest parsed;
    JAGE_CHECK(sh::parse_request_line(line, parsed));
    const std::string written = sh::request_line(parsed);
    sh::set_engine_library_path(library);
    JAGE_CHECK(written.find("lib:probe.slang") != std::string::npos && written.find("lib:rhi;lib:.") != std::string::npos);
    JAGE_CHECK(sh::parse_request_line(written, parsed));
}

JAGE_TEST(compile, request_lines_outside_lib_project_or_map_are_refused) {
    const jage::test::TempDir tmp("shader-req-roots", false);
    const std::string& base = tmp.path();
    const std::string proj = p::join(base, "proj"), outside = p::join(base, "outside");
    JAGE_CHECK(p::create_directories(p::join(proj, "shaders")) && p::create_directories(outside));
    const std::string secret = p::join(outside, "secret.slang");
    JAGE_CHECK(p::write_text(secret, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(1, 0, 0, 1); }\n"));
    const std::string before = sh::project_root();
    sh::clear_path_maps();
    sh::set_project_root("");
    const auto make_line = [](std::string_view src, std::string_view search) {
        return std::string("jage-shader-request:1\t") + std::string(src) + "\tfsMain\tfragment\tspirv\t\t0\t1\t\t" + std::string(search) + "\ttest\t";
    };
    sh::CompileRequest parsed;
    for (const std::string& bad : {make_line(secret, "lib:rhi"), make_line("plain.slang", "lib:rhi"), make_line("lib:rhi/flat.slang", "/"), make_line("lib:rhi/flat.slang", "/project/shaders"),
                                   make_line("project:shaders/ok.slang", "lib:rhi"), make_line("lib:../../outside/secret.slang", "lib:rhi")}) {
        const bool ok = sh::parse_request_line(bad, parsed);
        if (ok) std::printf("    accepted bad request line: %s\n", bad.c_str());
        JAGE_CHECK(!ok);
    }
    sh::set_project_root(proj);
    for (const std::string& bad : {make_line("project:../outside/secret.slang", "lib:rhi"), make_line("lib:rhi/flat.slang", "project:../outside"),
                                   make_line("project:/outside/file.slang", "lib:rhi")}) {
        const bool ok = sh::parse_request_line(bad, parsed);
        if (ok) std::printf("    accepted climbing request line: %s\n", bad.c_str());
        JAGE_CHECK(!ok);
    }
    sh::add_path_map("/device/sdk", p::join(proj, "shaders"));
    JAGE_CHECK(sh::parse_request_line(make_line("project:shaders/ok.slang", "lib:rhi;project:shaders;/device/sdk"), parsed));
    JAGE_CHECK(parsed.search_paths.size() == 3);
    JAGE_CHECK(!sh::parse_request_line(make_line("lib:rhi/flat.slang", "/device/sdk_other"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("lib:rhi/flat.slang", "lib:../outside"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("lib:/rhi/flat.slang", "lib:rhi"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("project:C:/flat.slang", "lib:rhi"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("/device/sdk/../outside/file.slang", "lib:rhi"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("lib:rhi/flat.slang", "/device/sdk/../outside"), parsed));
    JAGE_CHECK(p::create_directory_link(outside, p::join(proj, "shaders/out")));
    JAGE_CHECK(!sh::parse_request_line(make_line("/device/sdk/out/file.slang", "lib:rhi"), parsed));
    JAGE_CHECK(!sh::parse_request_line(make_line("lib:rhi/flat.slang", "/device/sdk/out"), parsed));
    const jage::core::Command* precompile_cmd = jage::core::find_command("shader-precompile");
    JAGE_CHECK(precompile_cmd != nullptr);
    if (precompile_cmd != nullptr) {
        const std::string req_file = p::join(base, "bad_requests.txt");
        JAGE_CHECK(p::write_text(req_file, make_line("lib:rhi/flat.slang", "/") + "\n"));
        const std::string mapped = "/new/path=" + proj;
        const std::string_view args[] = {req_file, "--project", proj, "--map", mapped};
        const auto root = sh::project_resolved_root();
        JAGE_CHECK(jage::core::run_command(*precompile_cmd, args) == 1);
        JAGE_CHECK(root == sh::project_resolved_root());
        JAGE_CHECK(!sh::parse_request_line(make_line("/new/path/one.slang", "lib:rhi"), parsed));
        JAGE_CHECK(sh::parse_request_line(make_line("/device/sdk/good.slang", "lib:rhi"), parsed));
    }
    sh::clear_path_maps();
    sh::set_project_root(before);
    JAGE_CHECK(p::remove_directory(base));
}
#endif

// An entry the file does not declare is refused with its call site, counted, never recorded as a miss.
JAGE_TEST(compile, a_missing_entry_is_a_clear_error_with_its_call_site_and_never_a_recorded_miss) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_21("shader-missing-entry", false);
    const std::string& dir = dir_tmp_21.path();
    sh::set_cache_directory(dir);
    const std::string lib = sh::engine_library_path();
    const std::string rhi = p::join(lib, "rhi"), renderer = p::join(lib, "renderer");
    // the scan: the entries the renderer asks for exist, the vertex entry it used to ask scene_copy.slang for does not
    JAGE_CHECK(sh::declares_entry(p::join(rhi, "flat.slang"), "vsMain"));
    JAGE_CHECK(sh::declares_entry(p::join(renderer, "scene_copy.slang"), "fsCopy") && sh::declares_entry(p::join(renderer, "scene_copy.slang"), "fsBoxDownsample"));
    JAGE_CHECK(!sh::declares_entry(p::join(renderer, "scene_copy.slang"), "vsMain"));
    JAGE_CHECK(!sh::declares_entry(p::join(renderer, "scene_copy.slang"), "fsCop"));  // a prefix is not the entry
    JAGE_CHECK(sh::declares_entry(p::join(renderer, "fullscreen_vs.slang"), "vsMain"));
    sh::CompileRequest req;
    req.source_path = p::join(renderer, "scene_copy.slang");
    req.search_paths = {rhi, renderer};
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    req.site = "material_passes.cpp:136";
    const std::uint64_t before = sh::missing_entry_requests();
    const sh::CompileResult bad = compile_file(req);
    JAGE_CHECK(!bad.ok && bad.code.empty());
    JAGE_CHECK(bad.diagnostics.find("entry point 'vsMain' (vertex) does not exist in scene_copy.slang") != std::string::npos);
    JAGE_CHECK(bad.diagnostics.find("requested by material_passes.cpp:136") != std::string::npos);
    JAGE_CHECK(sh::missing_entry_requests() == before + 1);
    JAGE_CHECK(!p::exists(sh::missing_requests_file()));  // nothing to precompile
    req.site.clear();
    JAGE_CHECK(compile_file(req).diagnostics.find("requested by an unknown call site") != std::string::npos);
    // the call site travels in the request line and an older line without it still reads
    req.site = "features.cpp:60";
    sh::CompileRequest back;
    JAGE_CHECK(sh::parse_request_line(sh::request_line(req), back) && back.site == "features.cpp:60" && back.entry == "vsMain");
    std::string old_line = sh::request_line(req);
    for (int field = 0; field < 2; ++field) old_line.erase(old_line.rfind('\t'));  // without the disabled warnings and the site
    JAGE_CHECK(sh::parse_request_line(old_line, back) && back.site.empty());
    JAGE_CHECK(sh::site_of(std::source_location::current()).rfind("test_shaders.cpp:", 0) == 0);
    JAGE_CHECK(!p::exists(dir) || p::remove_directory(dir));
}

// Profile rules: non-uniform indexing is an error in the low profile and a warning elsewhere; per-draw indices are clean.
JAGE_TEST(uniformity, profiles_reject_or_warn_and_per_draw_indices_are_clean) {
    const jage::test::TempDir dir_tmp_22("shader-uniformity", false);
    const std::string& dir = dir_tmp_22.path();
    const std::string shared_cache = sh::cache_directory();
    sh::set_cache_directory(dir);
    JAGE_CHECK(sh::profile_rules("low").non_uniform_index == sh::RuleSeverity::Error && sh::profile_rules("low").bindless_table == sh::BindlessTable::ConstantBuffer);
    JAGE_CHECK(sh::profile_rules("desktop").non_uniform_index == sh::RuleSeverity::Warning && sh::profile_rules("").bindless_table == sh::BindlessTable::StorageBuffer);
    const struct { const char* entry; sh::Stage stage; const char* resource; bool marked; } bad[] = {
        {"fsPerPixel", sh::Stage::Fragment, "texture", false},
        {"fsPerVertex", sh::Stage::Fragment, "texture", false},
        {"fsPerPixelBranch", sh::Stage::Fragment, "texture", false},
        {"csPerThread", sh::Stage::Compute, "buffer", false},
    };
    for (const auto& b : bad) {
        for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv}) {
            const sh::CompileResult sw = compile_test("per_pixel.slang", b.entry, b.stage, target, "low");
            const bool found = !sw.non_uniform.empty() && sw.non_uniform.front().resource == b.resource && sw.non_uniform.front().marked == b.marked;
            if (sw.ok || !found) std::printf("    low %s: ok %d, %zu findings\n%s\n", b.entry, sw.ok ? 1 : 0, sw.non_uniform.size(), sw.diagnostics.c_str());
            JAGE_CHECK(!sw.ok && found && sw.diagnostics.find("error: non-uniform resource index") != std::string::npos);
            if (!found) continue;
            const bool located = sw.non_uniform.front().location.find("per_pixel.slang:") != std::string::npos;  // the inlined call chain reaches the test shader
            if (!located) std::printf("    %s located at '%s'\n", b.entry, sw.non_uniform.front().location.c_str());
            JAGE_CHECK(located);
            const sh::CompileResult desk = compile_test("per_pixel.slang", b.entry, b.stage, target, "desktop");
            JAGE_CHECK(desk.ok && !desk.non_uniform.empty() && desk.diagnostics.find("warning: non-uniform resource index") != std::string::npos);
            const sh::CompileResult again = compile_test("per_pixel.slang", b.entry, b.stage, target, "desktop");
            JAGE_CHECK(again.ok && again.from_cache && again.non_uniform.size() == desk.non_uniform.size() && again.diagnostics.find("warning:") != std::string::npos);  // the cache keeps the finding
        }
    }
    // tricky paths: the flagged ones must be found; an early return, a discard and a warp reduction stay clean
    std::size_t tricky = 0;
    for (const auto& [entry, stage] : sh::declared_entries([] { std::string t; (void)p::read_text(p::join(JAGE_SHADER_TEST_DIR, "tricky.slang"), t); return t; }())) {
        const bool flag = entry.find("Flag") != std::string::npos, reject = entry.find("Reject") != std::string::npos;
        for (const sh::Target target : {sh::Target::Spirv, sh::Target::Metal}) {
            const sh::CompileResult r = compile_test("tricky.slang", entry.c_str(), stage, target, "low");
            bool as_expected = flag ? (!r.ok && !r.non_uniform.empty()) : (r.ok && r.non_uniform.empty());
            if (reject) {
                // no SPIR-V form, so no check: refused in every profile (Metal says why)
                const sh::CompileResult desk = compile_test("tricky.slang", entry.c_str(), stage, target, "desktop");
                as_expected = !r.ok && !desk.ok && (target == sh::Target::Spirv || desk.diagnostics.find("needs the SPIR-V form") != std::string::npos);
            }
            if (!as_expected) std::printf("    tricky %s (%s): ok %d, %zu findings\n%s\n", entry.c_str(), std::string(sh::target_name(target)).c_str(), r.ok ? 1 : 0, r.non_uniform.size(), r.diagnostics.c_str());
            JAGE_CHECK(as_expected);
            ++tricky;
        }
    }
    JAGE_CHECK(tricky == 24);
    // NonUniformResourceIndex on an array of resources: recognised as marked, rejected all the same
    for (const sh::Target target : {sh::Target::Spirv, sh::Target::Hlsl}) {
        const sh::CompileResult marked = compile_test("marked.slang", "fsMarked", sh::Stage::Fragment, target, "low");
        const sh::CompileResult unmarked = compile_test("marked.slang", "fsUnmarked", sh::Stage::Fragment, target, "low");
        const sh::CompileResult warned = compile_test("marked.slang", "fsMarked", sh::Stage::Fragment, target, "desktop");
        JAGE_CHECK(!marked.ok && marked.non_uniform.size() == 1 && marked.non_uniform[0].marked && marked.diagnostics.find("(marked NonUniformResourceIndex)") != std::string::npos);
        JAGE_CHECK(!unmarked.ok && unmarked.non_uniform.size() == 1 && !unmarked.non_uniform[0].marked);
        JAGE_CHECK(warned.ok && warned.non_uniform.size() == 1);
    }
    for (const auto& [entry, stage] : sh::declared_entries([] { std::string t; (void)p::read_text(p::join(JAGE_SHADER_TEST_DIR, "per_draw.slang"), t); return t; }())) {
        for (const char* profile : {"low", "desktop"}) {
            const sh::CompileResult r = compile_test("per_draw.slang", entry.c_str(), stage, sh::Target::Metal, profile);
            if (!r.ok || !r.non_uniform.empty()) std::printf("    %s %s:\n%s\n", profile, entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok && r.non_uniform.empty());
        }
    }
    // the table path follows the profile: 64 KiB constant buffers in the low profile, storage buffers elsewhere
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl}) {
        const sh::CompileResult sw = compile_test("per_draw.slang", "fsPerDraw", sh::Stage::Fragment, target, "low");
        const sh::CompileResult desk = compile_test("per_draw.slang", "fsPerDraw", sh::Stage::Fragment, target, "desktop");
        JAGE_CHECK(sw.ok && desk.ok && sw.key != desk.key);
        int windows = 0, tables = 0;
        // Metal's window holds resource ids, which Slang does not count as uniform bytes
        for (const sh::Binding& b : sw.bindings) if ((b.name == "gTextures" || b.name == "gTexturesCube" || b.name == "gSamplers" || b.name == "gBuffers") && b.kind == sh::BindingKind::ConstantBuffer && (b.size == 65536 || target == sh::Target::Metal)) ++windows;
        for (const sh::Binding& b : desk.bindings) if ((b.name == "gTextures" || b.name == "gTexturesCube" || b.name == "gSamplers" || b.name == "gBuffers") && b.kind == sh::BindingKind::StorageBuffer) ++tables;
        if (windows != 4 || tables != 4) std::printf("    %s: %d windows, %d tables\n", std::string(sh::target_name(target)).c_str(), windows, tables);
        JAGE_CHECK(windows == 4 && tables == 4);
    }
    // the parameter-block cap
    const sh::CompileResult twelve = compile_test("parameter_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Metal, "low", {"MORE=0"});
    const sh::CompileResult thirteen = compile_test("parameter_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Metal, "low", {"MORE=1"});
    JAGE_CHECK(twelve.ok && !thirteen.ok && thirteen.diagnostics.find("13 parameter-block buffers") != std::string::npos);
    // a profile's constant-buffer limit counts the push block and the four table windows; the engine's profiles set none
    JAGE_CHECK(sh::profile_rules("low").max_constant_buffers == 0 && sh::profile_rules("desktop").max_constant_buffers == 0);
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl}) {
        const sh::CompileResult nine = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, target, "low", {"MORE=0"});
        const sh::CompileResult ten = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, target, "low", {"MORE=1"});
        const sh::CompileResult desk = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, target, "desktop", {"MORE=1"});
        std::uint32_t count = 0;
        for (const sh::Binding& b : ten.bindings) if (b.kind == sh::BindingKind::ConstantBuffer || b.kind == sh::BindingKind::PushConstant) ++count;
        const std::string over = sh::constant_buffer_excess(ten.bindings, count - 1);
        const bool fits = sh::constant_buffer_excess(nine.bindings, count - 1).empty() && sh::constant_buffer_excess(ten.bindings, count).empty() && sh::constant_buffer_excess(ten.bindings, 0).empty();
        if (!nine.ok || !ten.ok || !desk.ok || !fits) std::printf("    %s: %u buffers %s%s%s\n", std::string(sh::target_name(target)).c_str(), count, nine.diagnostics.c_str(), ten.diagnostics.c_str(), over.c_str());
        JAGE_CHECK(nine.ok && ten.ok && desk.ok && fits && over.find(std::to_string(count) + " constant buffers") != std::string::npos);
    }
    // a port sets its profile's limit in its platform data: the stage over it fails, one at it compiles, also from an entry cached without the limit
    sh::set_cache_directory(p::join(dir, "limit"));
    const sh::CompileResult cached = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Spirv, "limit-test", {"MORE=1"});
    JAGE_CHECK(cached.ok);
    p::add_platform_data(jage::core::json::Value(jage::core::json::Object{{"shader_limits", jage::core::json::Value(jage::core::json::Object{{"limit-test",
        jage::core::json::Value(jage::core::json::Object{{"max_constant_buffers", jage::core::json::Value(std::int64_t{10})}})}})}}));
    const sh::CompileResult at = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Spirv, "limit-test", {"MORE=0"});
    const sh::CompileResult over_limit = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Spirv, "limit-test", {"MORE=1"});
    if (!at.ok || over_limit.ok) std::printf("    limit-test: %s%s\n", at.diagnostics.c_str(), over_limit.diagnostics.c_str());
    JAGE_CHECK(at.ok && !over_limit.ok && over_limit.from_cache && over_limit.diagnostics.find("the profile allows 10 per stage") != std::string::npos);
    // a pipeline list's replay reads the entry by key in the running profile and gets the same refusal
    const std::string running = sh::default_profile();
    sh::set_default_profile("limit-test");
    sh::CompileResult replayed;
    const bool replay_read = sh::read_entry(cached.key, replayed);
    sh::set_default_profile(running);
    if (replay_read) std::printf("    limit-test: the replay read the entry over the limit\n");
    JAGE_CHECK(!replay_read && replayed.diagnostics.find("the profile allows 10 per stage") != std::string::npos);
    // a malformed limit is refused by name, never read as no limit
    p::add_platform_data(jage::core::json::Value(jage::core::json::Object{{"shader_limits", jage::core::json::Value(jage::core::json::Object{
        {"wrap-test", jage::core::json::Value(jage::core::json::Object{{"max_constant_buffers", jage::core::json::Value(std::int64_t{4294967296})}})},
        {"text-test", jage::core::json::Value(jage::core::json::Object{{"max_constant_buffers", jage::core::json::Value("10")}})},
        {"flag-test", jage::core::json::Value(jage::core::json::Object{{"storage_textures", jage::core::json::Value("false")}})},
        {"spelling-test", jage::core::json::Value(jage::core::json::Object{{"max_constant_buffer", jage::core::json::Value(std::int64_t{10})}})}})}}));
    for (const char* malformed : {"wrap-test", "text-test", "flag-test", "spelling-test"}) {
        const sh::CompileResult refused = compile_test("constant_buffers.slang", "fsMain", sh::Stage::Fragment, sh::Target::Spirv, malformed, {"MORE=1"});
        if (refused.ok) std::printf("    %s compiled\n", malformed);
        JAGE_CHECK(!refused.ok && refused.diagnostics.find(std::string("shader_limits.") + malformed + ".") != std::string::npos);
    }
    // the pass on its own rejects words that are not SPIR-V
    bool parsed = true;
    const std::uint32_t junk[] = {1, 2, 3, 4, 5, 6};
    JAGE_CHECK(sh::find_non_uniform_resource_indexing(junk, parsed).empty() && !parsed);
    sh::set_cache_directory(shared_cache);
    JAGE_CHECK(p::remove_directory(dir));
}

// Bug: JAGE_GLSL_ES_COMPUTE was defined only for a glsl-es compute entry, so ocean.slang's #if on it warned (E15205) in a fresh SPIR-V low compile.
JAGE_TEST(compile, every_engine_define_is_defined_on_every_target_profile_and_stage) {
    const jage::test::TempDir dir_tmp("shader-engine-defines", false);
    const std::string& dir = dir_tmp.path();
    const std::string shared_cache = sh::cache_directory();
    JAGE_CHECK(p::create_directories(dir));
    sh::set_cache_directory(p::join(dir, "cache"));
    static const char* const kDefines[] = {"JAGE_BINDLESS_CONSTANT_TABLE", "JAGE_BINDLESS_NATIVE_HANDLES", "JAGE_PROFILE_LOW", "JAGE_BINDLESS_PLATFORM_FETCH",
                                           "JAGE_VULKAN_BINDINGS", "JAGE_BINDLESS_SLOTS", "JAGE_RECORD_TEXTURES", "JAGE_GLSL_ES_COMPUTE", "JAGE_SHADOW_PENUMBRA"};
    std::string source = "RWStructuredBuffer<float> gOut;\nstatic const float kSum = 0.0\n";
    // what a code editor reads a shader with is the same set, with the values of a desktop compile
    std::string values;
    const std::vector<std::string> common = sh::common_defines();
    for (const char* name : kDefines) JAGE_CHECK(std::any_of(common.begin(), common.end(), [&](const std::string& d) { return d.starts_with(std::string(name) + "="); }));
    for (const std::string& define : common) {
        const std::string name = define.substr(0, define.find('='));
        source += "#if " + name + "\n    + 1.0\n#endif\n";
        values += "#if " + name + " != " + define.substr(name.size() + 1) + "\n#error " + name + " has another value\n#endif\n";
    }
    source += ";\n[shader(\"compute\")] [numthreads(64, 1, 1)] void csMain(uint3 id : SV_DispatchThreadID) { gOut[id.x] = kSum; }\n"
              "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kSum, 0.0, 0.0, 1.0); }\n";
    JAGE_CHECK(p::write_text(p::join(dir, "defines.slang"), source));
    const struct { sh::Target target; std::string_view profile; } kRows[] = {
        {sh::Target::Metal, ""}, {sh::Target::Metal, "low"}, {sh::Target::Spirv, ""}, {sh::Target::Spirv, "low"},
        {sh::Target::Hlsl, ""}, {sh::Target::Hlsl, "low"}, {sh::Target::GlslEs, sh::kSlotsProfile}};
    std::size_t clean = 0;
    for (const auto& row : kRows) {
        for (const auto& [entry, stage] : {std::pair{"csMain", sh::Stage::Compute}, std::pair{"fsMain", sh::Stage::Fragment}}) {
            sh::CompileRequest req;
            req.source_path = p::join(dir, "defines.slang");
            req.entry = entry;
            req.stage = stage;
            req.target = row.target;
            req.profile = std::string(row.profile);
            const sh::CompileResult r = compile_file(req);
            const bool ok = r.ok && !r.from_cache && r.diagnostics.find("undefined identifier") == std::string::npos;
            if (!ok) std::printf("    %s '%s' %s:\n%s\n", std::string(sh::target_name(row.target)).c_str(), std::string(row.profile).c_str(), entry, r.diagnostics.c_str());
            JAGE_CHECK(ok);
            if (ok) ++clean;
        }
    }
    std::printf("    %zu compiles with every engine define\n", clean);
    JAGE_CHECK(p::write_text(p::join(dir, "values.slang"), values + "[shader(\"fragment\")] float4 fsMain() : SV_Target { return 0.0; }\n"));
    sh::CompileRequest valued;
    valued.source_path = p::join(dir, "values.slang");
    valued.entry = "fsMain";
    valued.stage = sh::Stage::Fragment;
    valued.target = sh::Target::Spirv;
    const sh::CompileResult same = compile_file(valued);
    if (!same.ok) std::printf("%s\n", same.diagnostics.c_str());
    JAGE_CHECK(same.ok);
    sh::set_cache_directory(shared_cache);
    JAGE_CHECK(p::remove_directory(dir));
}

// Bug: a cache hit returned no compiler warnings, so a probe saw E15205 only on a miss; an entry of the form before is compiled again.
JAGE_TEST(compile, a_cached_entry_gives_the_warnings_of_its_compile) {
    const jage::test::TempDir dir_tmp("shader-cached-warnings", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string shared_cache = sh::cache_directory();
    const std::string cache = p::join(dir, "cache");
    sh::set_cache_directory(cache);
    JAGE_CHECK(p::write_text(p::join(dir, "part.slang"), "#if JAGE_TEST_UNDEFINED_IN_PART\nstatic const float kPart = 0.5;\n#else\nstatic const float kPart = 0.25;\n#endif\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "warns.slang"), "#include \"part.slang\"\n#if JAGE_TEST_UNDEFINED_IN_MAIN\n#endif\n"
                                                          "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(kPart, 0.0, 0.0, 1.0); }\n"));
    sh::CompileRequest req;
    req.source_path = p::join(dir, "warns.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    req.profile = "low";
    const sh::CompileResult first = compile_file(req);
    const sh::CompileResult second = compile_file(req);
    std::printf("    miss:\n%s    hit:\n%s", first.diagnostics.c_str(), second.diagnostics.c_str());
    JAGE_CHECK(first.ok && !first.from_cache && first.diagnostics.find("JAGE_TEST_UNDEFINED_IN_MAIN") != std::string::npos &&
               first.diagnostics.find("JAGE_TEST_UNDEFINED_IN_PART") != std::string::npos && first.diagnostics.find(dir) == std::string::npos);
    JAGE_CHECK(second.ok && second.from_cache && second.diagnostics == first.diagnostics && second.compiler_warnings == first.compiler_warnings);
    const std::string entry = p::join(cache, sh::key_hex(first.key) + ".bin");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(entry, bytes) && bytes.size() > 4 && bytes == sh::compiled_entry(second));
    JAGE_CHECK(std::string(bytes.begin(), bytes.end()).find(dir) == std::string::npos);
    // the same entry in the form before (its magic) in another cache, which the process has not read yet
    const std::uint32_t before = 0x48534656u;
    std::memcpy(bytes.data(), &before, 4);
    const std::string other = p::join(dir, "other");
    sh::set_cache_directory(other);
    JAGE_CHECK(p::create_directories(other) && p::write_file(p::join(other, sh::key_hex(first.key) + ".bin"), bytes));
    const sh::CompileResult again = compile_file(req);
    JAGE_CHECK(again.ok && !again.from_cache && again.diagnostics == first.diagnostics);
    sh::set_cache_directory(shared_cache);
    JAGE_CHECK(p::remove_directory(dir));
}

// The audit gate: every engine library entry compiles clean in the low profile, for Metal and SPIR-V. It compiles through the user's shader cache: a hit carries its findings, so an unchanged entry is checked in full by its cached result.
JAGE_TEST(uniformity, a_comment_behind_an_attribute_hides_no_entry) {
    const auto entries = sh::declared_entries(R"(
[shader("compute")]  // source: own, manual "A section"
[numthreads(8, 8, 1)]  // a group
// what it does (in short)
void csOne(uint3 at : SV_DispatchThreadID) {}
[shader("fragment")] // source: own
float4 fsTwo() : SV_Target { return 0; }
[shader("vertex")] float4 vsThree() : SV_Position { return 0; }
)");
    const std::vector<std::pair<std::string, sh::Stage>> want = {{"csOne", sh::Stage::Compute}, {"fsTwo", sh::Stage::Fragment}, {"vsThree", sh::Stage::Vertex}};
    JAGE_CHECK(entries == want);
}

JAGE_TEST(uniformity, the_engine_library_is_clean_in_the_low_profile) {
    const std::string lib = sh::engine_library_path();
    std::size_t checked = 0;
    // every folder of the library, recursively: a new subsystem folder can never be missed
    std::vector<std::string> subs{"."};
    for (std::size_t i = 0; i < subs.size(); ++i) {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(p::join(lib, subs[i]), entries)) continue;
        for (const p::FileInfo& e : entries) if (e.directory) subs.push_back(subs[i] == "." ? e.name : subs[i] + "/" + e.name);
    }
    std::vector<std::string> seen_files;
    for (const std::string& sub : subs) {
        std::vector<p::FileInfo> files;
        if (!p::list_directory(p::join(lib, sub), files)) continue;
        for (const p::FileInfo& info : files) {
            const std::string& file = info.name;
            if (info.directory || p::extension(file) != ".slang") continue;
            seen_files.push_back(sub + "/" + file);
            const std::string path = p::join(p::join(lib, sub), file);
            std::string text;
            if (!p::read_text(path, text)) continue;
            const std::vector<std::pair<std::string, sh::Stage>> declared = sh::declared_entries(text);
            for (std::size_t index = 0; index < declared.size(); ++index) {
                if (!swept_entry(file, index, declared.size())) continue;
                const auto& [entry, stage] = declared[index];
                for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv}) {
                    sh::CompileRequest req;
                    req.source_path = path;
                    req.search_paths = sh::library_search_paths(path);
                    req.entry = entry;
                    req.stage = stage;
                    req.target = target;
                    req.profile = "low";
                    const sh::CompileResult r = compile_file(req);
                    if (!r.ok) std::printf("    %s %s (%s):\n%s\n", file.c_str(), entry.c_str(), std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
                    JAGE_CHECK(r.ok && r.non_uniform.empty());
                    // Metal buffer indices stay below the vertex streams (rhi kParameterSlotLimit, 24)
                    if (target == sh::Target::Metal) for (const sh::Binding& b : r.bindings) {
                        if ((b.kind == sh::BindingKind::ConstantBuffer || b.kind == sh::BindingKind::StorageBuffer) && b.slot >= 24) std::printf("    %s %s: %s at buffer index %u\n", file.c_str(), entry.c_str(), b.name.c_str(), b.slot);
                        JAGE_CHECK(!(b.kind == sh::BindingKind::ConstantBuffer || b.kind == sh::BindingKind::StorageBuffer) || b.slot < 24);
                    }
                    ++checked;
                }
            }
        }
    }
    std::printf("    %zu entry points and targets clean\n", checked);
    JAGE_CHECK(checked > 40);
    for (const char* must : {"rhi/bindless.slang", "renderer/lit.slang", "ui/canvas.slang", "splash/splash_composite.slang", "splash/splash_blur.slang"})
        JAGE_CHECK(std::find(seen_files.begin(), seen_files.end(), std::string(must)) != seen_files.end());
}

// Every motion site of the library takes its current position from an interpolated copy of its own projected vertex position; each
// file holds exactly its listed sites, each with a first argument its row allows, so a world-position or pixel form names its file.
JAGE_TEST(uniformity, every_motion_site_takes_its_current_clip_position_from_its_own_stream) {
    const std::string lib = sh::engine_library_path();
    std::vector<std::string> subs{"."};
    for (std::size_t i = 0; i < subs.size(); ++i) {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(p::join(lib, subs[i]), entries)) continue;
        for (const p::FileInfo& e : entries) if (e.directory) subs.push_back(subs[i] == "." ? e.name : subs[i] + "/" + e.name);
    }
    const std::string declaration = "public float4 motion_out(float4 clip_now, float4 clip_prev, float reactive) { return float4(((clip_now.xy / max(clip_now.w, 1e-5) - gCamera.jitter.xy) - clip_prev.xy / max(clip_prev.w, 1e-5)) * float2(0.5, -0.5), 0, reactive); }";
    const std::map<std::string, std::size_t> expected_out = {
        {"renderer/lit.slang", 2}, {"renderer/ground_splat.slang", 2}, {"renderer/shadergraph.slang", 3}, {"renderer/particles.slang", 1},
        {"renderer/terrain_lit.slang", 1}, {"renderer/terrain_cdlod.slang", 1}, {"renderer/impostor.slang", 1}, {"renderer/hlod.slang", 1},
        {"renderer/water_common.slang", 1}, {"renderer/water.slang", 1}, {"renderer/skinned_velocity.slang", 2}, {"renderer/sprite.slang", 1}, {"renderer/plain_lit_surface.slang", 1}, {"renderer/world_text.slang", 1}};
    const std::map<std::string, std::size_t> expected_ndc = {{"renderer/skybox.slang", 1}};
    // the first argument each file's sites may pass: the interpolated clip_now, the impostor its reconstructed point
    const std::map<std::string, std::set<std::string>> allowed_first = {
        {"renderer/lit.slang", {"i.clip_now"}}, {"renderer/ground_splat.slang", {"i.clip_now"}}, {"renderer/shadergraph.slang", {"i.clip_now", "clip_now"}},
        {"renderer/particles.slang", {"i.clip_now"}}, {"renderer/terrain_lit.slang", {"i.clip_now"}}, {"renderer/terrain_cdlod.slang", {"i.clip_now"}},
        {"renderer/impostor.slang", {"clip"}}, {"renderer/hlod.slang", {"i.clip_now"}}, {"renderer/water_common.slang", {"clip_now"}}, {"renderer/water.slang", {"i.clip_now"}},
        {"renderer/skinned_velocity.slang", {"i.clip_now"}}, {"renderer/sprite.slang", {"i.clip_now"}}, {"renderer/plain_lit_surface.slang", {"clip_now"}}, {"renderer/world_text.slang", {"i.now"}}};
    const auto allowed = [&allowed_first](const std::string& file, const std::string& a) {
        const auto row = allowed_first.find(file);
        return row != allowed_first.end() && row->second.count(a) != 0;
    };
    const auto calls = [](const std::string& text, const std::string& name, std::vector<std::string>& first) {
        for (std::size_t at = text.find(name + "("); at != std::string::npos; at = text.find(name + "(", at + 1)) {
            if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) != 0 || text[at - 1] == '_')) continue;
            if (at >= 7 && text.compare(at - 7, 7, "float4 ") == 0) continue;
            std::size_t k = at + name.size() + 1;
            int depth = 0;
            while (k < text.size() && !(depth == 0 && (text[k] == ',' || text[k] == ')'))) {
                if (text[k] == '(') ++depth;
                if (text[k] == ')') --depth;
                ++k;
            }
            first.push_back(text.substr(at + name.size() + 1, k - at - name.size() - 1));
        }
    };
    std::map<std::string, std::size_t> found_out, found_ndc;
    std::size_t sites = 0, refused = 0, declarations = 0;
    for (const std::string& sub : subs) {
        std::vector<p::FileInfo> files;
        if (!p::list_directory(p::join(lib, sub), files)) continue;
        for (const p::FileInfo& info : files) {
            if (info.directory || p::extension(info.name) != ".slang") continue;
            const std::string file = sub == "." ? info.name : sub + "/" + info.name;
            std::string raw;
            if (!p::read_text(p::join(p::join(lib, sub), info.name), raw)) continue;
            if (raw.find(declaration) != std::string::npos) ++declarations;
            std::string text;
            for (std::size_t at = 0; at < raw.size();) {
                if (raw.compare(at, 2, "//") == 0) { at = raw.find('\n', at); if (at == std::string::npos) break; continue; }
                if (raw.compare(at, 2, "/*") == 0) { at = raw.find("*/", at); if (at == std::string::npos) break; at += 2; continue; }
                text += raw[at++];
            }
            std::vector<std::string> out, ndc;
            calls(text, "motion_out", out);
            calls(text, "motion_of_ndc", ndc);
            if (!out.empty()) found_out[file] = out.size();
            if (!ndc.empty()) found_ndc[file] = ndc.size();
            sites += out.size();
            for (const std::string& a : out) if (!allowed(file, a)) { std::printf("    %s: motion_out(%s, ...)\n", file.c_str(), a.c_str()); ++refused; }
        }
    }
    const auto compare = [&refused](const char* name, const std::map<std::string, std::size_t>& want, const std::map<std::string, std::size_t>& got) {
        std::set<std::string> files;
        for (const auto& kv : want) files.insert(kv.first);
        for (const auto& kv : got) files.insert(kv.first);
        for (const std::string& file : files) {
            const std::size_t w = want.count(file) != 0 ? want.at(file) : 0, g = got.count(file) != 0 ? got.at(file) : 0;
            if (w != g) { std::printf("    %s: %zu %s calls, %zu expected\n", file.c_str(), g, name, w); ++refused; }
        }
    };
    compare("motion_out", expected_out, found_out);
    compare("motion_of_ndc", expected_ndc, found_ndc);
    std::printf("    %zu motion_out call sites, %zu refused, %zu declarations of the helper\n", sites, refused, declarations);
    JAGE_CHECK(refused == 0 && declarations == 1);
}

// A profile's platform library is searched, turns on the platform fetch and is part of the derivation key.
JAGE_TEST(platform, a_profile_library_supplies_the_descriptor_fetch) {
    const std::string lib = p::join(sh::engine_library_path(), "rhi");
    const jage::test::TempDir tmp_tmp_23("shaders-platform-library", false);
    const std::string& tmp = tmp_tmp_23.path();
    JAGE_CHECK(p::create_directories(tmp));
    // a fresh derivation cache: every compile below is a real one the first time
    const std::string previous_cache = sh::cache_directory();
    const jage::test::TempDir cache_tmp_24("shaders-platform-cache", false);
    const std::string& cache = cache_tmp_24.path();
    sh::set_cache_directory(cache);
    std::string module;
    JAGE_CHECK(p::read_text(p::join(JAGE_SHADER_PLATFORM_LIBRARY, "platform_bindless.slang"), module));
    JAGE_CHECK(p::write_text(p::join(tmp, "platform_bindless.slang"), module));
    sh::CompileRequest req;
    req.source_path = p::join(lib, "textured.slang");
    req.search_paths.push_back(lib);
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Glsl;
    req.profile = "platform-test";
    auto text = [](const sh::CompileResult& r) { return std::string(r.code.begin(), r.code.end()); };
    const sh::CompileResult plain = compile_file(req);
    JAGE_CHECK(plain.ok && !plain.from_cache && text(plain).find("gFixtureResources") == std::string::npos);
    sh::set_platform_library("platform-test", tmp);
    JAGE_CHECK(sh::platform_library("platform-test") == tmp && sh::platform_library("low").empty());
    const sh::CompileResult with = compile_file(req);
    if (!with.ok) std::printf("    %s\n", with.diagnostics.c_str());
    JAGE_CHECK(with.ok && !with.from_cache && with.key != plain.key && text(with).find("gFixtureResources") != std::string::npos);
    // a changed platform module is a new derivation
    JAGE_CHECK(p::write_text(p::join(tmp, "platform_bindless.slang"), module + "\n// changed\n"));
    const sh::CompileResult changed = compile_file(req);
    JAGE_CHECK(changed.ok && changed.key != with.key && !changed.from_cache);
    // other profiles and the default fetch are untouched
    sh::set_platform_library("platform-test", "");
    const sh::CompileResult again = compile_file(req);
    JAGE_CHECK(again.ok && again.key == plain.key && again.from_cache);
    sh::set_cache_directory(previous_cache);
    (void)p::remove_directory(tmp);
    (void)p::remove_directory(cache);
}

// Stochastic sampling (manual 15, "Stochastic sampling"): a variant without kLitStochastic and a terrain stage without JAGE_TERRAIN_CELLS
// hold none of its code, and every form of it compiles for every target
JAGE_TEST(compile, stochastic_sampling_folds_out_of_the_plain_forms_and_compiles_for_every_target) {
    const jage::test::TempDir cache_tmp("shaders-stochastic-cache", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    constexpr std::uint32_t kStochastic = 1u << 14, kLit = 3158144u;
    struct Form { const char* file; std::string entry; };
    const Form forms[] = {{"lit.slang", "fsLit<" + std::to_string(kLit) + ">"},
                          {"lit.slang", "fsLitDepthNormals<" + std::to_string(kLit) + ">"},
                          {"ground_splat.slang", "fsGroundSplatLit<" + std::to_string(kLit) + ">"},
                          {"terrain_lit.slang", "fsMain"},
                          {"terrain_lit.slang", "fsDepthNormals"},
                          {"terrain_cdlod.slang", "fsTerrain"},
                          {"terrain_cdlod.slang", "fsTerrainHoles"}};
    const sh::Target kStochasticTargets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::GlslEs
#if defined(_WIN32)
                                             , sh::Target::Dxil
#endif
    };
    struct Case { const char* file; bool on; };
    std::vector<Case> cases;
    std::vector<sh::CompileRequest> requests;
    for (std::size_t t = 0; t < std::size(kStochasticTargets); ++t) {
        const sh::Target target = kStochasticTargets[t];
        for (std::size_t form = 0; form < std::size(forms); ++form) {
            if (!on_diagonal({t, form}, {std::size(kStochasticTargets), std::size(forms)})) continue;
            const Form& f = forms[form];
            for (const bool on : {false, true}) {
                sh::CompileRequest req;
                req.source_path = p::join(p::join(lib, "renderer"), f.file);
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = sh::Stage::Fragment;
                req.target = target;
                if (target == sh::Target::GlslEs) req.profile = std::string(sh::kSlotsProfile);
                req.entry = f.entry;
                const bool generic = f.entry.find('<') != std::string::npos;
                if (on && generic) req.entry = f.entry.substr(0, f.entry.find('<')) + "<" + std::to_string(kLit | kStochastic) + ">";
                if (on && !generic) req.defines.emplace_back("JAGE_TERRAIN_CELLS=1");
                requests.push_back(std::move(req));
                cases.push_back({f.file, on});
            }
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const sh::CompileResult& r = results[i];
        const auto [file, on] = cases[i];
        const std::string& entry = requests[i].entry;
        const sh::Target target = requests[i].target;
        if (!r.ok) std::printf("    %s %s %s: %s\n", file, entry.c_str(), on ? "on" : "off", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        if (!r.ok || target == sh::Target::Spirv || target == sh::Target::Dxil) continue;
        const std::string code(r.code.begin(), r.code.end());
        const bool has = code.find("stochastic") != std::string::npos;
        if (has != on) std::printf("    %s %s %s: stochastic code %s\n", file, entry.c_str(), on ? "on" : "off", has ? "present" : "missing");
        JAGE_CHECK(has == on);
    }
    sh::set_cache_directory(previous_cache);
}

// Lying snow and the rain's wetness (manual 38): a plain forward fragment holds the code of neither, with one every surface's compiles for every target
JAGE_TEST(compile, lying_snow_and_wetness_fold_out_of_the_plain_forms_and_compile_for_every_target) {
    const jage::test::TempDir cache_tmp("shaders-snow-cache", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    struct Form { const char* file; const char* entry; };
    const Form forms[] = {{"lit.slang", "fsLit<3158144>"}, {"ground_splat.slang", "fsGroundSplatLit<3158144>"}, {"terrain_lit.slang", "fsMain"}, {"terrain_cdlod.slang", "fsTerrain"}, {"terrain_cdlod.slang", "fsTerrainHoles"}, {"impostor.slang", "fsImpostor<0>"}, {"hlod.slang", "fsHlod<0>"}};
    struct Lies { const char* name; const char* define; const char* code; };
    const Lies lies[] = {{"nothing", nullptr, nullptr}, {"snow", "JAGE_SNOW=1", "snow_on"}, {"wetness", "JAGE_WET=1", "wet_surface"}};
    const sh::Target targets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::GlslEs, sh::Target::Wgsl};
    std::vector<sh::CompileRequest> requests;
    for (std::size_t t = 0; t < std::size(targets); ++t) {
        for (std::size_t form = 0; form < std::size(forms); ++form) {
            // Metal shows every surface, the other targets take turns
            if (t != 0 && !on_diagonal({t, form}, {std::size(targets), std::size(forms)})) continue;
            for (const Lies& on : lies) {
                sh::CompileRequest req;
                req.source_path = p::join(p::join(lib, "renderer"), forms[form].file);
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = sh::Stage::Fragment;
                req.target = targets[t];
                if (targets[t] == sh::Target::GlslEs) req.profile = std::string(sh::kSlotsProfile);
                req.entry = forms[form].entry;
                if (on.define != nullptr) req.defines.emplace_back(on.define);
                requests.push_back(std::move(req));
            }
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const Lies& on = lies[i % std::size(lies)];
        const std::string what = std::string(p::file_name(requests[i].source_path)) + " " + requests[i].entry + " under " + on.name;
        if (!results[i].ok) std::printf("    %s: %s\n", what.c_str(), results[i].diagnostics.c_str());
        JAGE_CHECK(results[i].ok);
        if (!results[i].ok || requests[i].target == sh::Target::Spirv) continue;
        const std::string code(results[i].code.begin(), results[i].code.end());
        for (const Lies& other : lies) {
            if (other.code == nullptr) continue;
            const bool has = code.find(other.code) != std::string::npos;
            if (has != (&other == &on)) std::printf("    %s: the code of the %s %s\n", what.c_str(), other.name, has ? "present" : "missing");
            JAGE_CHECK(has == (&other == &on));
        }
    }
    sh::set_cache_directory(previous_cache);
}

// The mist and the water in front of a surface (manual 38, "Mist"): an opaque forward fragment holds the read of neither, a blended one both
JAGE_TEST(compile, the_mist_and_the_waters_way_are_in_the_blended_forms_alone) {
    const jage::test::TempDir cache_tmp("shaders-blended-cache", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    struct Form { const char* file; const char* entry; };
    const Form forms[] = {{"lit.slang", "fsLit<12416>"}, {"lit.slang", "fsMain"}, {"particles.slang", "fsMain"}};
    std::vector<sh::CompileRequest> requests;
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Hlsl}) {
        for (const Form& form : forms) {
            for (const bool blended : {false, true}) {
                sh::CompileRequest req;
                req.source_path = p::join(p::join(lib, "renderer"), form.file);
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = sh::Stage::Fragment;
                req.target = target;
                req.entry = form.entry;
                if (blended) req.defines.emplace_back("JAGE_BLENDED=1");
                requests.push_back(std::move(req));
            }
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const bool blended = i % 2 == 1;
        const std::string what = std::string(p::file_name(requests[i].source_path)) + " " + requests[i].entry + (blended ? " blended" : " opaque");
        if (!results[i].ok) std::printf("    %s: %s\n", what.c_str(), results[i].diagnostics.c_str());
        JAGE_CHECK(results[i].ok);
        if (!results[i].ok) continue;
        const std::string code(results[i].code.begin(), results[i].code.end());
        for (const char* name : {"through_mist", "water_path"}) {
            const bool has = code.find(name) != std::string::npos;
            if (has != blended) std::printf("    %s: %s %s\n", what.c_str(), name, has ? "present" : "missing");
            JAGE_CHECK(has == blended);
        }
    }
    sh::set_cache_directory(previous_cache);
}

// Skin shading (manual 15, "Skin shading"): a Lit variant without kLitSkin holds no skin code, and kLitSkin compiles for every target.
JAGE_TEST(compile, skin_shading_folds_out_of_plain_lit_and_compiles_for_every_target) {
    const jage::test::TempDir cache_tmp("shaders-skin-cache", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    constexpr std::uint32_t kSkin = 1u << 15, kLitDesktop = 12416u, kLitLow = 36712576u;
    const sh::Target kSkinTargets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::GlslEs};
    const std::uint32_t kSkinBases[] = {kLitDesktop, kLitLow};
    enum class Kind { Plain, Skin, Split, DepthNormals, Scatter };
    std::vector<Kind> kinds;
    std::vector<sh::CompileRequest> requests;
    const auto add = [&](sh::CompileRequest req, Kind kind) {
        requests.push_back(std::move(req));
        kinds.push_back(kind);
    };
    for (std::size_t t = 0; t < std::size(kSkinTargets); ++t) {
        const sh::Target target = kSkinTargets[t];
        for (std::size_t b = 0; b < std::size(kSkinBases); ++b) {
            if (!on_diagonal({t, b}, {std::size(kSkinTargets), std::size(kSkinBases)})) continue;
            const std::uint32_t base = kSkinBases[b];
            for (const bool on : {false, true}) {
                sh::CompileRequest req;
                req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = sh::Stage::Fragment;
                req.target = target;
                if (target == sh::Target::GlslEs) req.profile = std::string(sh::kSlotsProfile);
                req.entry = "fsLit<" + std::to_string(on ? (base | kSkin) : base) + ">";
                add(std::move(req), on ? Kind::Skin : Kind::Plain);
            }
        }
    }
    // Screen-space split skin entries (kLitSkinSplit) and skin_scatter.slang across desktop targets.
    constexpr std::uint32_t kSkinSplit = 1u << 27;
    const sh::Target kSplitTargets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl};
    const std::vector<std::vector<std::string>> kSplitDefines = {{"JAGE_FORWARD_SKIN=1"}, {"JAGE_FORWARD_SKIN=1", "JAGE_FORWARD_DEPTH=1"}, {"JAGE_FORWARD_SKIN=1", "JAGE_FORWARD_MOTION=1"}};
    const std::vector<std::pair<std::string, sh::Stage>> kScatter = {{"vsMain", sh::Stage::Vertex}, {"fsMain", sh::Stage::Fragment}, {"fsDebug", sh::Stage::Fragment}};
    for (std::size_t t = 0; t < std::size(kSplitTargets); ++t) {
        const sh::Target target = kSplitTargets[t];
        for (std::size_t d = 0; d < kSplitDefines.size(); ++d) {
            if (!on_diagonal({t, d}, {std::size(kSplitTargets), kSplitDefines.size()})) continue;
            const std::vector<std::string>& defs = kSplitDefines[d];
            sh::CompileRequest req;
            req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.stage = sh::Stage::Fragment;
            req.target = target;
            req.defines = defs;
            req.entry = "fsLit<" + std::to_string(kLitDesktop | kSkin | kSkinSplit) + ">";
            add(std::move(req), Kind::Split);
        }
        {
            sh::CompileRequest dn;
            dn.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
            dn.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            dn.stage = sh::Stage::Fragment;
            dn.target = target;
            dn.entry = "fsLitDepthNormals<" + std::to_string(kLitDesktop | kSkinSplit) + ">";
            add(std::move(dn), Kind::DepthNormals);
        }
        for (std::size_t e = 0; e < kScatter.size(); ++e) {
            if (!on_diagonal({t, e}, {std::size(kSplitTargets), kScatter.size()})) continue;
            const auto& [entry, stage] = kScatter[e];
            sh::CompileRequest sc;
            sc.source_path = p::join(p::join(lib, "renderer"), "skin_scatter.slang");
            sc.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            sc.stage = stage;
            sc.target = target;
            sc.entry = entry;
            add(std::move(sc), Kind::Scatter);
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const sh::CompileResult& r = results[i];
        const std::string file(p::file_name(requests[i].source_path));
        if (!r.ok) std::printf("    %s %s: %s\n", file.c_str(), requests[i].entry.c_str(), r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const bool on = kinds[i] == Kind::Skin;
        if (!r.ok || (!on && kinds[i] != Kind::Plain) || requests[i].target == sh::Target::Spirv) continue;
        const std::string code(r.code.begin(), r.code.end());
        const bool has = code.find("skin_lookup_diffuse") != std::string::npos || code.find("skin_transmission") != std::string::npos || code.find("skin_shade_") != std::string::npos;
        if (has != on) std::printf("    lit.slang %s: skin code %s\n", requests[i].entry.c_str(), has ? "present" : "missing");
        JAGE_CHECK(has == on);
    }
    sh::set_cache_directory(previous_cache);
}

// The world terrain's mask form (manual 42, "Mask maps and the height blend"): its stages without kLitTerrainMasks hold no mask code
JAGE_TEST(compile, terrain_masks_fold_out_of_the_plain_world_terrain_stages) {
    const jage::test::TempDir cache_tmp("shaders-terrain-masks-cache", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    const sh::Target kMaskTargets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::GlslEs
#if defined(_WIN32)
                                       , sh::Target::Dxil
#endif
    };
    const char* const kMaskEntries[] = {"fsTerrain", "fsTerrainHoles"};
    struct Case { bool cells, masks; };
    std::vector<Case> cases;
    std::vector<sh::CompileRequest> requests;
    for (std::size_t t = 0; t < std::size(kMaskTargets); ++t) {
        const sh::Target target = kMaskTargets[t];
        for (std::size_t e = 0; e < std::size(kMaskEntries); ++e) {
            const char* entry = kMaskEntries[e];
            for (const bool cells : {false, true}) {
                if (!on_diagonal({t, e, cells ? 1u : 0u}, {std::size(kMaskTargets), std::size(kMaskEntries), 2})) continue;
                for (const bool masks : {false, true}) {
                    sh::CompileRequest req;
                    req.source_path = p::join(p::join(lib, "renderer"), "terrain_cdlod.slang");
                    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                    req.stage = sh::Stage::Fragment;
                    req.target = target;
                    if (target == sh::Target::GlslEs) req.profile = std::string(sh::kSlotsProfile);
                    req.entry = entry;
                    if (cells) req.defines.emplace_back("JAGE_TERRAIN_CELLS=1");
                    if (!masks) req.defines.emplace_back("JAGE_TERRAIN_NO_MASKS=1");
                    requests.push_back(std::move(req));
                    cases.push_back({cells, masks});
                }
            }
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const sh::CompileResult& r = results[i];
        const auto [cells, masks] = cases[i];
        const char* entry = requests[i].entry.c_str();
        const sh::Target target = requests[i].target;
        if (!r.ok) std::printf("    %s cells %d masks %d: %s\n", entry, cells ? 1 : 0, masks ? 1 : 0, r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        if (!r.ok || target == sh::Target::Spirv || target == sh::Target::GlslEs || target == sh::Target::Dxil) continue;
        const std::string code(r.code.begin(), r.code.end());
        // the mask texel of the first corner, and what the masks add to metallic, smoothness and occlusion
        for (const char* word : {"mk0", "masked_by"}) {
            const bool has = code.find(word) != std::string::npos;
            if (has != masks) std::printf("    %s cells %d masks %d: mask code %s (%s)\n", entry, cells ? 1 : 0, masks ? 1 : 0, has ? "present" : "missing", word);
            JAGE_CHECK(has == masks);
        }
    }
    sh::set_cache_directory(previous_cache);
}

// Generic entry points: each argument set is its own derivation; the emitted function keeps the plain name.
JAGE_TEST(compile, generic_entry_points_specialise_by_their_arguments) {
    const jage::test::TempDir cache_tmp_25("shaders-generic-cache", false);
    const std::string& cache = cache_tmp_25.path();
    const std::string previous_cache = sh::cache_directory();
    (void)p::remove_directory(cache);
    sh::set_cache_directory(cache);
    JAGE_CHECK(sh::entry_function_name("fsLit<12416>") == "fsLit" && sh::entry_function_name("fsMain") == "fsMain");
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "renderer"), "lit.slang");
    req.search_paths = {p::join(sh::engine_library_path(), "rhi"), p::join(sh::engine_library_path(), "renderer")};
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    req.profile = "low";
    req.entry = "fsLit<1024>";  // Unlit
    const sh::CompileResult unlit = compile_file(req);
    if (!unlit.ok) std::printf("    %s\n", unlit.diagnostics.c_str());
    req.entry = "fsLit<3158144>";  // Lit with the reduced lighting and the ambient probe per vertex
    const sh::CompileResult lit = compile_file(req);
    JAGE_CHECK(unlit.ok && lit.ok && unlit.key != lit.key && unlit.non_uniform.empty() && lit.non_uniform.empty());
    const std::string msl(lit.code.begin(), lit.code.end());
    JAGE_CHECK(msl.find(" fsLit(") != std::string::npos && msl.find("fsLit<") == std::string::npos);
    sh::CompileRequest back;
    JAGE_CHECK(sh::parse_request_line(sh::request_line(req), back) && back.entry == "fsLit<3158144>");
    req.entry = "fsLit<not_a_value>";
    const sh::CompileResult bad = compile_file(req);
    JAGE_CHECK(!bad.ok && !bad.diagnostics.empty());
    req.entry = "fsMain";  // the uber entry beside the generic ones
    JAGE_CHECK(compile_file(req).ok);
    sh::set_cache_directory(previous_cache);
    (void)p::remove_directory(cache);
}

// Project shaders record relative to the project root; other absolute prefixes resolve through path maps.
JAGE_TEST(platform, project_paths_and_path_maps_resolve_on_the_host) {
    sh::set_project_root("/device/game");
    sh::CompileRequest req;
    req.source_path = "/device/game/shaders/water.slang";
    req.search_paths = {"/device/game/shaders", "/device/sdk/include"};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Glsl;
    const std::string line = sh::request_line(req);
    JAGE_CHECK(line.find("project:shaders/water.slang") != std::string::npos && line.find("/device/game") == std::string::npos && line.find("/device/sdk/include") != std::string::npos);
    const jage::test::TempDir host("shader-project-map", false);
    const std::string game = p::join(host.path(), "game"), outside = p::join(host.path(), "outside");
    JAGE_CHECK(p::create_directories(p::join(game, "shaders")) && p::create_directories(outside));
    const std::string resolved = p::resolved_path(game);
    sh::set_project_root(game);
    sh::add_path_map("/device/sdk", p::join(game, "shaders"));
    sh::CompileRequest back;
    JAGE_CHECK(sh::parse_request_line(line, back));
    JAGE_CHECK(back.source_path == resolved + "/shaders/water.slang" && back.search_paths.size() == 2 && back.search_paths[0] == resolved + "/shaders" && back.search_paths[1] == resolved + "/shaders/include");
    // a project: value that climbs out or passes a link out of the project does not parse
    JAGE_CHECK(p::create_directory_link(outside, p::join(game, "shaders/out")));
    std::string out_line = line, climb_line = line;
    out_line.replace(out_line.find("project:shaders/water.slang"), 27, "project:shaders/out/water.slang");
    climb_line.replace(climb_line.find("project:shaders/water.slang"), 27, "project:../outside/water.slang");
    JAGE_CHECK(!sh::parse_request_line(out_line, back) && !sh::parse_request_line(climb_line, back));
    std::string search_line = line;
    search_line.replace(search_line.find("project:shaders;"), 16, "project:shaders/out;");
    JAGE_CHECK(!sh::parse_request_line(search_line, back));
    sh::clear_path_maps();
    sh::set_project_root("");
    JAGE_CHECK(sh::project_root().empty());
    // A Windows request file keeps its flags across the round trip.
    sh::add_path_map("/device/shaders", p::join(game, "shaders"));
    sh::CompileRequest lib;
    lib.source_path = p::join(p::join(sh::engine_library_path(), "renderer"), "lit.slang");
    lib.search_paths = {p::join(sh::engine_library_path(), "rhi"), "/device/shaders"};
    lib.entry = "fsMain";
    lib.stage = sh::Stage::Fragment;
    lib.target = sh::Target::Glsl;
    lib.profile = "low";
    lib.defines = {"A=1", "B"};
    lib.optimize = false;
    lib.site = "shaders.platform";
    const std::string lib_line = sh::request_line(lib);
    JAGE_CHECK(lib_line.find("lib:renderer/lit.slang") != std::string::npos && lib_line.find("lib:rhi") != std::string::npos);
    sh::CompileRequest lib_back;
    JAGE_CHECK(sh::parse_request_line(lib_line + "\r\n", lib_back));
    JAGE_CHECK(p::normalize(lib_back.source_path) == p::normalize(lib.source_path) && lib_back.entry == "fsMain" && lib_back.stage == sh::Stage::Fragment && lib_back.target == sh::Target::Glsl);
    JAGE_CHECK(lib_back.profile == "low" && lib_back.defines == lib.defines && !lib_back.optimize && !lib_back.debug_info && lib_back.search_paths.size() == 2 && lib_back.search_paths[1] == resolved + "/shaders");
    JAGE_CHECK(lib_back.site == "shaders.platform");
    // an older file has no site and no disabled warnings field: its CR LF line ends in the search paths
    sh::CompileRequest old_back;
    JAGE_CHECK(sh::parse_request_line(lib_line.substr(0, lib_line.rfind('\t', lib_line.rfind('\t') - 1)) + "\r\n", old_back) && old_back.site.empty() && old_back.search_paths.size() == 2 && old_back.search_paths[1] == resolved + "/shaders");
    sh::clear_path_maps();
    JAGE_CHECK(!sh::parse_request_line(lib_line, lib_back));  // unmapped absolute search path is refused
    JAGE_CHECK(!sh::parse_request_line("not a request", lib_back));
    JAGE_CHECK(sh::missing_requests_file() == p::join(sh::cache_directory(), "missing.txt"));
    {
        const sh::ProjectRootScope working_directory(".");
        sh::CompileRequest dot_req;
        dot_req.source_path = "shaders/post.slang";
        dot_req.search_paths = {"shaders", p::join(sh::engine_library_path(), "rhi")};
        dot_req.entry = "fsMain";
        dot_req.stage = sh::Stage::Fragment;
        dot_req.target = sh::Target::Glsl;
        const std::string dot_line = sh::request_line(dot_req);
        JAGE_CHECK(dot_line.find("\tproject:shaders/post.slang\t") != std::string::npos);
        JAGE_CHECK(dot_line.find("\tproject:shaders;lib:rhi\t") != std::string::npos);
        sh::CompileRequest dot_back;
        JAGE_CHECK(sh::parse_request_line(dot_line, dot_back));
        JAGE_CHECK(dot_back.source_path == p::join(p::resolved_path("."), "shaders/post.slang"));
        JAGE_CHECK(dot_back.search_paths.size() == 2 && dot_back.search_paths[0] == p::join(p::resolved_path("."), "shaders"));
    }
}

// Only FSR renderer entries search the dependency folders.
JAGE_TEST(platform, dependency_files_are_named_dep_and_only_fsr3_renderer_files_search_their_folders) {
    const jage::test::TempDir deps("shader-dependency-root");
    std::string saved;
    const bool had_env = p::get_env("JAGE_SHADER_DEPENDENCIES", saved);
    JAGE_CHECK(p::set_env("JAGE_SHADER_DEPENDENCIES", deps.path()));
    const std::string root = sh::dependency_library_path(), lib = sh::engine_library_path();
    JAGE_CHECK(root == p::normalize(deps.path()));
    const std::string headers = p::join(root, "fidelityfx/upscalers/fsr3/include/gpu"), core = p::join(root, "fidelityfx/api/internal/gpu");
    JAGE_CHECK(p::create_directories(headers) && p::create_directories(core));
    JAGE_CHECK(p::write_text(p::join(core, "ffx_core.h"), "// fixture\n"));
    const std::string fsr_source = p::join(p::join(lib, "renderer"), "fsr3_accumulate.slang");
    const std::vector<std::string> fsr = sh::library_search_paths(fsr_source);
    JAGE_CHECK(fsr == std::vector<std::string>({p::join(lib, "rhi"), p::join(lib, "renderer"), headers, core}));
    JAGE_CHECK(sh::library_search_paths(p::join(p::join(lib, "renderer"), "lit.slang")).size() == 2);
    JAGE_CHECK(sh::library_search_paths(p::join(p::join(lib, "rhi"), "fsr3_accumulate.slang")).size() == 2);
    JAGE_CHECK(sh::library_search_paths(p::join(p::join(lib, "water"), "fsr3_accumulate.slang")).size() == 2);
    sh::CompileRequest req;
    req.source_path = fsr_source;
    req.search_paths = fsr;
    req.entry = "csMain";
    req.stage = sh::Stage::Compute;
    req.target = sh::Target::Spirv;
    const std::string line = sh::request_line(req);
    JAGE_CHECK(line.find("lib:renderer/fsr3_accumulate.slang") != std::string::npos && line.find("dep:fidelityfx/upscalers/fsr3/include/gpu;dep:fidelityfx/api/internal/gpu") != std::string::npos);
    JAGE_CHECK(line.find(root) == std::string::npos);
    sh::CompileRequest back;
    JAGE_CHECK(sh::parse_request_line(line, back) && back.search_paths.size() == 4 && p::canonical_path(back.search_paths[2]) == p::canonical_path(headers) && p::canonical_path(back.search_paths[3]) == p::canonical_path(core));
    req.source_path = p::join(core, "ffx_core.h");
    const std::string header_line = sh::request_line(req);
    JAGE_CHECK(header_line.find("dep:fidelityfx/api/internal/gpu/ffx_core.h") != std::string::npos && header_line.find(root) == std::string::npos);
    JAGE_CHECK(sh::parse_request_line(header_line, back) && p::canonical_path(back.source_path) == p::canonical_path(p::join(core, "ffx_core.h")));
    const auto request = [](std::string_view source, std::string_view search) {
        return "jage-shader-request:1\t" + std::string(source) + "\tcsMain\tcompute\tspirv\t\t0\t1\t\t" + std::string(search) + "\ttest\t";
    };
    JAGE_CHECK(!sh::parse_request_line(request("dep:../outside.slang", "lib:rhi"), back));
    JAGE_CHECK(!sh::parse_request_line(request("lib:rhi/flat.slang", "dep:../outside"), back));
    JAGE_CHECK(!sh::parse_request_line(request("dep:C:/outside.slang", "lib:rhi"), back));
    JAGE_CHECK(p::create_directory_link(lib, p::join(root, "link")));
    JAGE_CHECK(!sh::parse_request_line(request("dep:link/rhi/flat.slang", "lib:rhi"), back));
    JAGE_CHECK(!sh::parse_request_line(request("lib:rhi/flat.slang", "dep:link/rhi"), back));
    if (had_env) JAGE_CHECK(p::set_env("JAGE_SHADER_DEPENDENCIES", saved));
    else JAGE_CHECK(p::unset_env("JAGE_SHADER_DEPENDENCIES"));
}

namespace {
// The descriptor decorations and storage classes of a SPIR-V module, as the Vulkan device will read them.
struct SpirvLayout {
    bool ok = false;
    bool integer_dot = false;
    std::uint32_t version = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> descriptors;  // set, binding per decorated variable
    std::uint32_t push_constants = 0;
};
SpirvLayout spirv_layout(const std::vector<std::uint8_t>& code) {
    SpirvLayout l;
    std::vector<std::uint32_t> w(code.size() / 4);
    if (w.size() < 5) return l;
    std::memcpy(w.data(), code.data(), w.size() * 4);
    if (w[0] != 0x07230203u) return l;
    l.version = w[1];
    std::map<std::uint32_t, std::uint32_t> set, binding;
    for (std::size_t at = 5; at < w.size();) {
        const std::uint32_t count = w[at] >> 16, op = w[at] & 0xFFFFu;
        if (count == 0 || at + count > w.size()) return l;
        if (op == 17 && count == 2 && w[at + 1] == 6019) l.integer_dot = true;  // OpCapability DotProduct
        if (op == 71 && count >= 4 && w[at + 2] == 34) set[w[at + 1]] = w[at + 3];      // OpDecorate DescriptorSet
        if (op == 71 && count >= 4 && w[at + 2] == 33) binding[w[at + 1]] = w[at + 3];  // OpDecorate Binding
        if (op == 59 && count >= 4 && w[at + 3] == 9) ++l.push_constants;               // OpVariable PushConstant
        at += count;
    }
    for (const auto& [id, s] : set) l.descriptors.emplace_back(s, binding.contains(id) ? binding[id] : 0xFFFFFFFFu);
    l.ok = true;
    return l;
}
// How many arithmetic and extended instructions of a module read a value nobody set (OpUndef); a partly filled struct passed on counts for nothing.
std::size_t undefined_reads(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::set<std::uint32_t> undefined;
    std::size_t reads = 0;
    for (const bool find : {true, false}) {
        for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
            const std::size_t end = std::min(at + (w[at] >> 16), w.size());
            const std::uint32_t op = w[at] & 0xFFFFu;
            if (find && op == 1 && at + 2 < end) undefined.insert(w[at + 2]);
            const std::size_t first = op >= 126 && op <= 152 ? at + 3 : op == 12 ? at + 5 : end;  // OpSNegate to OpSMulExtended, OpExtInst
            if (!find) reads += std::any_of(w.begin() + static_cast<std::ptrdiff_t>(std::min(first, end)), w.begin() + static_cast<std::ptrdiff_t>(end), [&](std::uint32_t id) { return undefined.contains(id); }) ? 1u : 0u;
        }
    }
    return reads;
}
const sh::Binding* binding_named(const sh::CompileResult& r, std::string_view name) {
    for (const sh::Binding& b : r.bindings) if (b.name == name) return &b;
    return nullptr;
}
// the push block as the devices find it: gPush, or any binding reflected as push constants
const sh::Binding* push_block(const sh::CompileResult& r) {
    for (const sh::Binding& b : r.bindings) if (b.name == "gPush" || b.kind == sh::BindingKind::PushConstant) return &b;
    return nullptr;
}
}  // namespace

// The Vulkan layout on one shader: the push block is the stage's push constants, the tables sit in set 1, the heap in set 2 by descriptor type.
JAGE_TEST(vulkan, the_push_block_is_push_constants_the_tables_sit_in_set_1_and_the_heap_in_set_2) {
    const std::string lib = p::join(sh::engine_library_path(), "rhi");
    sh::CompileRequest req;
    req.source_path = p::join(lib, "textured.slang");
    req.search_paths.push_back(lib);
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    const sh::CompileResult r = compile_file(req);
    if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const SpirvLayout l = spirv_layout(r.code);
    JAGE_CHECK(l.ok && l.version == sh::kVulkanSpirvVersion && l.push_constants == 1);
    const sh::Binding* push = binding_named(r, "gPush");
    const sh::Binding* textures = binding_named(r, "gTextures");
    const sh::Binding* samplers = binding_named(r, "gSamplers");
    const sh::Binding* materials = binding_named(r, "gMaterials");
    JAGE_CHECK(push != nullptr && push->kind == sh::BindingKind::PushConstant && push->size == 16);
    JAGE_CHECK(textures != nullptr && textures->set == sh::kVulkanTableSet && textures->slot == static_cast<std::uint32_t>(sh::VulkanTable::Textures));
    JAGE_CHECK(samplers != nullptr && samplers->set == sh::kVulkanTableSet && samplers->slot == static_cast<std::uint32_t>(sh::VulkanTable::Samplers));
    JAGE_CHECK(materials != nullptr && materials->set == sh::kVulkanParameterSet && materials->kind == sh::BindingKind::StorageBuffer);
    auto has = [&](std::uint32_t set, std::uint32_t binding) { return std::find(l.descriptors.begin(), l.descriptors.end(), std::pair{set, binding}) != l.descriptors.end(); };
    JAGE_CHECK(has(sh::kVulkanHeapSet, static_cast<std::uint32_t>(sh::VulkanHeap::SampledImage)) && has(sh::kVulkanHeapSet, static_cast<std::uint32_t>(sh::VulkanHeap::Sampler)));
    const auto parameters = std::count_if(l.descriptors.begin(), l.descriptors.end(), [](const auto& d) { return d.first == sh::kVulkanParameterSet; });
    JAGE_CHECK(has(sh::kVulkanTableSet, 0) && has(sh::kVulkanTableSet, 4) && parameters == 1);  // gMaterials; gPush is no descriptor
    std::string diag;
    JAGE_CHECK(sh::validate_spirv(r.code, diag));
}

// Every module the validator is given is checked: a broken one fails with a diagnostic, and so does a compile whose module breaks the layout.
JAGE_TEST(vulkan, the_validator_and_the_layout_check_refuse_what_a_vulkan_device_could_not_take) {
    sh::CompileRequest req;
    req.source_path = p::join(sh::engine_library_path(), "probe.slang");
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    const sh::CompileResult r = compile_file(req);
    JAGE_CHECK(r.ok);
    std::string diag;
    JAGE_CHECK(sh::validate_spirv(r.code, diag) && diag.empty());
    std::vector<std::uint8_t> broken = r.code;
    broken[12] = 1; broken[13] = broken[14] = broken[15] = 0;  // id bound 1: every id is out of range
    JAGE_CHECK(!sh::validate_spirv(broken, diag) && diag.find("SPIR-V validation failed") != std::string::npos);
    const std::uint8_t text[] = {'n', 'o', 't', ' ', 's', 'p', 'i', 'r', '-', 'v', ' ', 'a', 't', ' ', 'a', 'l', 'l', '!', '!', '!'};
    JAGE_CHECK(!sh::validate_spirv(text, diag) && !diag.empty());
    const jage::test::TempDir base_tmp_26("shaders-vulkan-layout", false);
    const std::string& base = base_tmp_26.path();
    JAGE_CHECK(p::create_directories(base));
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(p::join(base, "cache"));
    auto compile_text = [&](const char* name, const std::string& text_) {
        JAGE_CHECK(p::write_text(p::join(base, name), text_));
        sh::CompileRequest q;
        q.source_path = p::join(base, name);
        q.entry = "fsMain";
        q.stage = sh::Stage::Fragment;
        q.target = sh::Target::Spirv;
        return compile_file(q);
    };
    // a resource outside sets 0 to 2
    const sh::CompileResult outside = compile_text("far.slang", "[vk::binding(0, 5)] Texture2D gFar;\nSamplerState gSampler;\n[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return gFar.Sample(gSampler, uv); }\n");
    JAGE_CHECK(!outside.ok && outside.diagnostics.find("descriptor set 5") != std::string::npos);
    // a resource of its own in the table set
    const sh::CompileResult table = compile_text("table.slang", "[vk::binding(3, 1)] Texture2D gMine;\nSamplerState gSampler;\n[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return gMine.Sample(gSampler, uv); }\n");
    JAGE_CHECK(!table.ok && table.diagnostics.find("gMine is in set 1") != std::string::npos);
    // a push block beyond Vulkan's guaranteed 128 bytes
    const sh::CompileResult big = compile_text("big.slang", "struct Push { float4 v[9]; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return gPush.v[8] * uv.x; }\n");
    JAGE_CHECK(!big.ok && big.diagnostics.find("144 bytes") != std::string::npos);
    // the same push block in 128 bytes is fine, and nothing failed was cached
    const sh::CompileResult fits = compile_text("fits.slang", "struct Push { float4 v[8]; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return gPush.v[7] * uv.x; }\n");
    if (!fits.ok) std::printf("    %s\n", fits.diagnostics.c_str());
    JAGE_CHECK(fits.ok && spirv_layout(fits.code).push_constants == 1);
    JAGE_CHECK(!compile_text("big.slang", "struct Push { float4 v[9]; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return gPush.v[8] * uv.x; }\n").from_cache);
    sh::set_cache_directory(previous_cache);
    (void)p::remove_directory(base);
}

JAGE_TEST(vulkan, clipmap_bounce_needs_no_integer_dot_product_feature) {
    const std::string lib = sh::engine_library_path();
    const auto check = [&](const char* path, const char* entry) {
        sh::CompileRequest req;
        req.target = sh::Target::Spirv;
        req.stage = sh::Stage::Compute;
        req.source_path = p::join(lib, path);
        req.search_paths = {p::join(lib, "rhi")};
        req.entry = entry;
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) std::printf("    %s: %s\n", entry, r.diagnostics.c_str());
        const SpirvLayout layout = spirv_layout(r.code);
        if (layout.integer_dot) std::printf("    %s requires shaderIntegerDotProduct\n", entry);
        JAGE_CHECK(r.ok && layout.ok && !layout.integer_dot);
    };
    check("renderer/scene_clipmap_gather.slang", "csGather");
    check("renderer/scene_clipmap_keep.slang", "csKeep");
    check("renderer/scene_clipmap_bounce_filter.slang", "csBounceFilter");
    check("renderer/scene_clipmap_fade.slang", "csFade");
    check("renderer/scene_clipmap_fade_keep.slang", "csFadeKeep");
}

// Acceptance: every engine entry is valid SPIR-V 1.3 in the layout with Metal's push block size (through the user's cache).
JAGE_TEST(vulkan, every_engine_entry_compiles_to_valid_spirv_1_3_in_the_vulkan_layout) {
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Spirv);
    const std::vector<sh::CompileRequest> requests = swept(library);
    std::size_t valid = 0;
    std::set<std::uint32_t> heap;
    for (sh::CompileRequest req : requests) {
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) std::printf("    %s %s:\n%s\n", req.source_path.c_str(), req.entry.c_str(), r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        if (!r.ok) continue;
        std::string diag;
        const SpirvLayout l = spirv_layout(r.code);
        const bool layout = l.ok && l.version == sh::kVulkanSpirvVersion && l.push_constants <= 1 && sh::validate_spirv(r.code, diag);
        if (!layout) std::printf("    %s %s: version %08x, %u push constant blocks, %s\n", req.source_path.c_str(), req.entry.c_str(), l.version, l.push_constants, diag.c_str());
        JAGE_CHECK(layout);
        for (const auto& [set, binding] : l.descriptors) {
            JAGE_CHECK(set <= sh::kVulkanHeapSet);
            if (set == sh::kVulkanTableSet) JAGE_CHECK(binding <= static_cast<std::uint32_t>(sh::VulkanTable::TexturesMS));
            if (set == sh::kVulkanHeapSet) heap.insert(binding);
        }
        if (const sh::Binding* push = binding_named(r, "gPush")) {
            req.target = sh::Target::Metal;
            const sh::CompileResult metal = compile_file(req);
            const sh::Binding* metal_push = metal.ok ? binding_named(metal, "gPush") : nullptr;
            const bool same = push->kind == sh::BindingKind::PushConstant && metal_push != nullptr && metal_push->size == push->size && push->size <= sh::kVulkanMaxPushConstantBytes;
            if (!same) std::printf("    %s %s: push block %u bytes on Vulkan, %u on Metal\n", req.source_path.c_str(), req.entry.c_str(), push->size, metal_push != nullptr ? metal_push->size : 0u);
            JAGE_CHECK(same);
        }
        if (layout) ++valid;
    }
    std::string bindings;
    for (const std::uint32_t b : heap) bindings += " " + std::to_string(b);
    std::printf("    %zu of %zu engine entry points valid SPIR-V 1.3 in the Vulkan layout; heap bindings used:%s\n", valid, requests.size(), bindings.c_str());
    JAGE_CHECK(library.size() > 150 && valid == requests.size());
    // the engine reads samplers, sampled images and buffers through the heap, and nothing outside the documented bindings
    for (const std::uint32_t b : heap) JAGE_CHECK(b <= static_cast<std::uint32_t>(sh::VulkanHeap::Other));
    JAGE_CHECK(heap.contains(static_cast<std::uint32_t>(sh::VulkanHeap::Sampler)) && heap.contains(static_cast<std::uint32_t>(sh::VulkanHeap::SampledImage)));
}

// Bug: a surface whose vertex normal nobody set drew on Metal and Vulkan, and D3D12's compiler refused it.
JAGE_TEST(vulkan, no_engine_entry_computes_with_a_value_nobody_set) {
    const jage::test::TempDir tmp("shaders-undefined");
    const auto reads = [&](const char* name, const char* set) {
        const std::string path = p::join(tmp.path(), name);
        JAGE_CHECK(p::write_text(path, std::string("struct Lit { float3 position; float3 normal; };\n[shader(\"fragment\")] float4 fsMain(float3 at : TEXCOORD0) : SV_Target { Lit s; s.position = at; ") + set + " return float4(s.position, dot(s.normal, at)); }\n"));
        sh::CompileRequest q;
        q.source_path = path;
        q.entry = "fsMain";
        q.stage = sh::Stage::Fragment;
        q.target = sh::Target::Spirv;
        const sh::CompileResult r = compile_file(q);
        JAGE_CHECK(r.ok);
        return undefined_reads(r.code);
    };
    JAGE_CHECK(reads("unset.slang", "") > 0 && reads("set.slang", "s.normal = at.zxy;") == 0);
    std::size_t found = 0;
    for (const sh::CompileRequest& req : swept(sh::library_requests(sh::Target::Spirv))) {
        const sh::CompileResult r = compile_file(req);
        const std::size_t n = r.ok ? undefined_reads(r.code) : 0;
        if (n != 0) std::printf("    %s %s: %zu instructions read a value nobody set\n", req.source_path.c_str(), req.entry.c_str(), n);
        found += n;
    }
    JAGE_CHECK(found == 0);
}

// Bug: the library's list named the relief's kernels without their define, so each sweep and `jage shader-library --build` compiled them empty
JAGE_TEST(vulkan, the_librarys_list_compiles_the_reliefs_kernels_whole) {
    for (const auto target : {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Spirv}) {
        for (const std::string_view profile : {std::string_view{}, std::string_view{"low"}}) {
            unsigned kernels = 0;
            for (const auto& req : sh::library_requests(target, profile)) {
                if (p::file_name(req.source_path) != "terrain_relief_compose.slang") continue;
                const sh::CompileResult r = compile_file(req);
                std::printf("    %s %s%s: %zu bytes\n", req.entry.c_str(), std::string(sh::target_name(target)).c_str(), profile.empty() ? "" : " low", r.code.size());
                JAGE_CHECK(r.ok && (r.code.size() > 5000) == profile.empty());
                ++kernels;
            }
            JAGE_CHECK(kernels == 3);
        }
    }
}

JAGE_TEST(vulkan, the_cloud_map_and_froxel_pass_share_the_same_push_layout) {
    for (const auto target : {sh::Target::Spirv, sh::Target::Metal, sh::Target::Hlsl, sh::Target::Glsl}) {
        unsigned stages = 0;
        for (const auto& req : sh::library_requests(target)) {
            if (req.entry != "csJageCloudVisibility" && req.entry != "csShafts" && req.entry != "csShaftsSmooth") continue;
            const auto shader = compile_file(req);
            const auto* push = push_block(shader);
            JAGE_CHECK(shader.ok && push != nullptr && push->size == 128);
            JAGE_CHECK(shader.threadgroup.size() == 3 && shader.threadgroup[0] == 8 && shader.threadgroup[1] == 8);
            ++stages;
        }
        JAGE_CHECK(stages == 3);
    }
}

// CloudParams mirrors a struct of the CPU (weather/src/render.cpp), whose static_assert sees the C++ side alone
JAGE_TEST(vulkan, the_cloud_march_reads_the_cpus_parameter_block) {
    for (const auto target : {sh::Target::Spirv, sh::Target::Metal, sh::Target::Hlsl, sh::Target::Glsl}) {
        unsigned stages = 0;
        for (const auto& req : sh::library_requests(target)) {
            if (req.entry != "fsMarch" || req.source_path.find("clouds.slang") == std::string::npos) continue;
            const auto shader = compile_file(req);
            const auto block = std::find_if(shader.bindings.begin(), shader.bindings.end(), [](const sh::Binding& b) { return b.name == "gCloud"; });
            JAGE_CHECK(shader.ok && block != shader.bindings.end() && block->size == 2752);
            ++stages;
        }
        JAGE_CHECK(stages > 0);
    }
}

// Bug: TerrainPush (ten words) reflected 48 bytes on Vulkan and 40 on Metal. Every engine push block has Metal's size on every target the CPU writes it for.
JAGE_TEST(vulkan, every_push_block_has_one_size_on_every_target) {
    // the targets whose devices take the CPU's block: Vulkan, D3D12 (DXIL has HLSL's layout) and the external platforms' GLSL
    const sh::Target targets[] = {sh::Target::Spirv, sh::Target::Hlsl, sh::Target::Glsl};
    std::size_t blocks = 0, compared = 0, differ = 0;
    const std::vector<sh::CompileRequest> requests = swept(sh::library_requests(sh::Target::Metal));
    for (sh::CompileRequest req : requests) {
        const sh::CompileResult metal = compile_file(req);
        const sh::Binding* push = metal.ok ? push_block(metal) : nullptr;
        if (push == nullptr) continue;
        ++blocks;
        if (push->size % 16 != 0) { ++differ; std::printf("    %s %s: push block %u bytes, not whole 16-byte rows\n", req.source_path.c_str(), req.entry.c_str(), push->size); }
        for (const sh::Target t : targets) {
            req.target = t;
            const sh::CompileResult other = compile_file(req);
            const sh::Binding* b = other.ok ? push_block(other) : nullptr;
            ++compared;
            if (b != nullptr && b->size == push->size) continue;
            ++differ;
            std::printf("    %s %s: push block %u bytes on %s%s, %u on Metal\n", req.source_path.c_str(), req.entry.c_str(), b != nullptr ? b->size : 0u, std::string(sh::target_name(t)).c_str(), other.ok ? "" : " (did not compile)", push->size);
        }
    }
    std::printf("    %zu push blocks, %zu compared on other targets, %zu differ\n", blocks, compared, differ);
    JAGE_CHECK((jage::test::sanitized() ? blocks * 10 > requests.size() * 3 : blocks > 100) && compared == blocks * std::size(targets) && differ == 0);
}

namespace {
// The table reads of a SPIR-V module (set 1) whose element index is not the table's mask applied by OpBitwiseAnd; empty when every read is masked.
std::vector<std::string> unmasked_table_reads(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::map<std::uint32_t, std::uint32_t> set, binding, constants, and_mask;
    std::vector<std::pair<std::size_t, std::uint32_t>> chains;  // word offset, op
    for (std::size_t at = 5; at < w.size();) {
        const std::uint32_t count = w[at] >> 16, op = w[at] & 0xFFFFu;
        if (count == 0 || at + count > w.size()) return {"unreadable module"};
        if (op == 71 && count >= 4 && w[at + 2] == 34) set[w[at + 1]] = w[at + 3];
        if (op == 71 && count >= 4 && w[at + 2] == 33) binding[w[at + 1]] = w[at + 3];
        if (op == 43 && count == 4) constants[w[at + 2]] = w[at + 3];  // OpConstant of 32 bits
        if (op == 65 || op == 66) chains.emplace_back(at, count);     // OpAccessChain, OpInBoundsAccessChain
        at += count;
    }
    for (std::size_t at = 5; at < w.size(); at += w[at] >> 16)
        if ((w[at] & 0xFFFFu) == 199 && (w[at] >> 16) == 5) {  // OpBitwiseAnd: the constant operand
            if (constants.contains(w[at + 4])) and_mask[w[at + 2]] = constants[w[at + 4]];
            else if (constants.contains(w[at + 3])) and_mask[w[at + 2]] = constants[w[at + 3]];
        }
    const auto mask_of = [](std::uint32_t b) { return b == static_cast<std::uint32_t>(sh::VulkanTable::Samplers) ? sh::kBindlessTableSamplers - 1 : b == static_cast<std::uint32_t>(sh::VulkanTable::Buffers) ? sh::kBindlessTableBuffers - 1 : sh::kBindlessTableTextures - 1; };
    std::map<std::uint32_t, std::uint32_t> arrays;  // a pointer to a table's runtime array -> its binding
    std::vector<std::string> out;
    for (const auto& [at, count] : chains) {
        const std::uint32_t result = w[at + 2], base = w[at + 3];
        const std::uint32_t* index = &w[at + 4];
        const std::size_t indices = count - 4;
        std::uint32_t table = 0xFFFFFFFFu, element = 0;
        if (set.contains(base) && set[base] == sh::kVulkanTableSet) {
            if (indices == 1) { arrays[result] = binding[base]; continue; }
            if (indices >= 2) { table = binding[base]; element = index[1]; }
        } else if (arrays.contains(base) && indices >= 1) {
            table = arrays[base];
            element = index[0];
        }
        if (table == 0xFFFFFFFFu) continue;
        if (constants.contains(element) && constants[element] <= mask_of(table)) continue;
        if (!and_mask.contains(element) || and_mask[element] != mask_of(table)) out.push_back("binding " + std::to_string(table) + " read with id " + std::to_string(element));
    }
    return out;
}
}  // namespace

namespace {
// The reads of a shader's own buffers (set 0) whose element index is another value minus one (OpISub 1, OpIAdd 0xFFFFFFFF) with no
// bound (UMin, OpBitwiseAnd, OpUMod) between the subtraction and the read; empty when there is none.
std::vector<std::string> unbounded_derived_reads(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::map<std::uint32_t, std::uint32_t> set, constants, glsl_sets;
    std::map<std::uint32_t, std::size_t> defs;  // result id -> word offset
    std::map<std::uint32_t, std::string> names;
    std::vector<std::size_t> chains;
    for (std::size_t at = 5; at < w.size();) {
        const std::uint32_t count = w[at] >> 16, op = w[at] & 0xFFFFu;
        if (count == 0 || at + count > w.size()) return {"unreadable module"};
        if (op == 71 && count >= 4 && w[at + 2] == 34) set[w[at + 1]] = w[at + 3];
        if (op == 5 && count >= 3) names[w[at + 1]] = reinterpret_cast<const char*>(&w[at + 2]);
        if (op == 43 && count == 4) constants[w[at + 2]] = w[at + 3];
        if (op == 11 && count >= 3) glsl_sets[w[at + 1]] = 1;                // OpExtInstImport
        if (op == 65 || op == 66) chains.push_back(at);
        if (op != 71 && op != 5 && count >= 3) defs[w[at + 2]] = at;       // result id of a typed instruction
        at += count;
    }
    // true when the value is another value minus one before any bound
    std::function<bool(std::uint32_t, int)> minus_one = [&](std::uint32_t id, int depth) {
        if (depth > 16 || !defs.contains(id)) return false;
        const std::size_t at = defs[id];
        const std::uint32_t op = w[at] & 0xFFFFu, count = w[at] >> 16;
        if ((op == 124 || op == 83 || op == 113) && count >= 4) return minus_one(w[at + 3], depth + 1);  // OpBitcast, OpCopyObject, OpUConvert
        if (op == 130 && count == 5) return (constants.contains(w[at + 4]) && constants[w[at + 4]] == 1u) || minus_one(w[at + 3], depth + 1);  // OpISub
        if (op == 128 && count == 5)                                                                                                        // OpIAdd
            return (constants.contains(w[at + 4]) && constants[w[at + 4]] == 0xFFFFFFFFu) || (constants.contains(w[at + 3]) && constants[w[at + 3]] == 0xFFFFFFFFu) ||
                   minus_one(w[at + 3], depth + 1) || minus_one(w[at + 4], depth + 1);
        return false;  // a bound (UMin, OpBitwiseAnd, OpUMod) or any other producer ends the search
    };
    std::vector<std::string> out;
    for (const std::size_t at : chains) {
        const std::uint32_t count = w[at] >> 16, base = w[at + 3];
        if (!set.contains(base) || set[base] != sh::kVulkanParameterSet || count < 6) continue;
        const std::uint32_t element = w[at + 5];  // member 0 of the buffer block, then the element
        if (minus_one(element, 0)) out.push_back((names.contains(base) ? names[base] : std::string("buffer")) + " read with id " + std::to_string(element));
    }
    return out;
}
}  // namespace

// Bug: the same hoisting reads a shader's own buffer with x - 1 behind x != 0 (main_light, probe, shadow entry) at 0xFFFFFFFF; every such
// index is bounded before the read, in the default and the low profile.
JAGE_TEST(vulkan, every_read_of_a_buffer_at_a_value_minus_one_is_bounded_before_it) {
    for (const std::string_view profile : {std::string_view{}, std::string_view{"low"}}) {
        const std::vector<sh::CompileRequest> requests = swept(sh::library_requests(sh::Target::Spirv, profile));
        std::size_t bad_entries = 0;
        for (const sh::CompileRequest& req : requests) {
            const sh::CompileResult r = compile_file(req);
            JAGE_CHECK(r.ok);
            if (!r.ok) continue;
            const std::vector<std::string> bad = unbounded_derived_reads(r.code);
            for (const std::string& b : bad) std::printf("    %s %s: %s\n", req.source_path.c_str(), req.entry.c_str(), b.c_str());
            if (!bad.empty()) ++bad_entries;
        }
        std::printf("    %s profile: %zu of %zu engine entry points read a buffer at an unbounded value minus one\n", profile.empty() ? "default" : "low", bad_entries, requests.size());
        JAGE_CHECK(!requests.empty() && bad_entries == 0);
    }
}

namespace {
// The colour outputs of a fragment's SPIR-V: the Location of every Output variable.
std::vector<std::uint32_t> fragment_output_locations(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::set<std::uint32_t> outputs;
    std::map<std::uint32_t, std::uint32_t> locations;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t op = w[at] & 0xFFFFu;
        if (op == 59 && w[at + 3] == 3) outputs.insert(w[at + 2]);         // OpVariable, StorageClass Output
        if (op == 71 && w[at + 2] == 30) locations[w[at + 1]] = w[at + 3];  // OpDecorate Location
    }
    std::vector<std::uint32_t> out;
    for (const auto& [id, location] : locations) if (outputs.contains(id)) out.push_back(location);
    std::sort(out.begin(), out.end());
    return out;
}
}  // namespace

// Bug: the forward fragments wrote velocity and depth into a pass with only the colour target (the Khronos layer's
// Undefined-Value-ShaderOutputNotConsumed-DynamicRendering on the Pixel 8a); they write them only with JAGE_FORWARD_MOTION, the depth alone with JAGE_FORWARD_DEPTH.
JAGE_TEST(vulkan, the_forward_fragments_write_velocity_and_depth_only_with_the_motion_targets) {
    const char* const kForward[][2] = {{"lit.slang", "fsMain"}, {"lit.slang", "fsLit<0>"}, {"ground_splat.slang", "fsGroundSplat"}, {"ground_splat.slang", "fsGroundSplatLit<0>"},
                                       {"particles.slang", "fsMain"}, {"particles.slang", "fsMainDebug"}, {"terrain_lit.slang", "fsMain"}, {"terrain_lit.slang", "fsMainDBuffer"},
                                       {"terrain_lit.slang", "fsMainDebug"}, {"terrain_lit.slang", "fsMainDBufferDebug"}, {"impostor.slang", "fsImpostor<0>"}, {"impostor.slang", "fsImpostor<19>"},
                                       {"hlod.slang", "fsHlod<0>"}, {"skybox.slang", "fsSky"}, {"water.slang", "fsMain0"}, {"water.slang", "fsMain1"}, {"water.slang", "fsMain2"}, {"water.slang", "fsMain3"},
                                       {"water.slang", "fsMain4"}, {"water.slang", "fsMain5"}, {"water.slang", "fsMain6"}, {"water.slang", "fsMain7"}, {"water.slang", "fsMain8"}, {"water.slang", "fsMain9"},
                                       {"water.slang", "fsMain10"}, {"water.slang", "fsMain11"}, {"water.slang", "fsMain12"}, {"water.slang", "fsMain13"}, {"water.slang", "fsMain14"},
                                       {"water.slang", "fsMain15"}, {"water.slang", "fsMain16"}, {"water.slang", "fsMain17"}, {"water.slang", "fsMain18"}, {"water.slang", "fsMain19"},
                                       {"water.slang", "fsMain20"}, {"water.slang", "fsMain21"}, {"water.slang", "fsMain22"}, {"water.slang", "fsMain23"},
                                       {"water.slang", "fsMain24"}, {"water.slang", "fsMain25"}, {"water.slang", "fsMain26"}, {"water.slang", "fsMain27"}, {"water.slang", "fsMain28"}, {"water.slang", "fsMain29"}, {"water.slang", "fsMain30"}, {"water.slang", "fsMain31"}, {"water.slang", "fsMain32"}, {"water.slang", "fsMain33"}, {"water.slang", "fsMain34"}, {"water.slang", "fsMain35"}, {"water.slang", "fsMain36"}, {"water.slang", "fsMain37"}, {"water.slang", "fsMain38"}, {"water.slang", "fsMain39"}, {"water.slang", "fsMain40"},
                                       {"water.slang", "fsMain41"}, {"water.slang", "fsMain42"}, {"water.slang", "fsMain43"}, {"water.slang", "fsMain44"}, {"water.slang", "fsMain45"}, {"water.slang", "fsMain46"}, {"water.slang", "fsMain47"}, {"water.slang", "fsMain48"}, {"water.slang", "fsMain49"}, {"water.slang", "fsMain50"}, {"water.slang", "fsMain51"}, {"water.slang", "fsMain52"},
                                       {"water_fall.slang", "fsMain0"}, {"water_fall.slang", "fsMain1"}, {"water_fall.slang", "fsMain2"}, {"water_fall.slang", "fsMain3"}, {"water_fall.slang", "fsMain4"}, {"water_fall.slang", "fsMain5"}, {"water_fall.slang", "fsMain6"}, {"water_fall.slang", "fsMain7"}};
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Spirv);
    // the table names every fragment entry of the water's program variants the library lists
    for (const auto& [name, variants] : {std::pair<std::string_view, std::size_t>{"water.slang", 53}, {"water_fall.slang", 8}}) {
        std::size_t water = 0, listed = 0;
        for (const sh::CompileRequest& r : library) if (p::file_name(r.source_path) == name && r.stage == sh::Stage::Fragment) ++water;
        for (const auto& [file, entry] : kForward) if (std::string_view(file) == name) ++listed;
        JAGE_CHECK(water == variants && listed == water);
    }
    for (std::size_t row = 0; row < std::size(kForward); ++row) {
        const auto& [file, entry] = kForward[row];
        std::size_t index = 0, rows = 0;
        for (std::size_t other = 0; other < std::size(kForward); ++other)
            if (std::string_view(kForward[other][0]) == file) { index += other < row ? 1 : 0; ++rows; }
        if (!swept_entry(file, index, rows)) continue;  // under a sanitizer one row of each file
        const auto it = std::find_if(library.begin(), library.end(), [&](const sh::CompileRequest& r) { return p::file_name(r.source_path) == file; });
        JAGE_CHECK(it != library.end());
        if (it == library.end()) continue;
        sh::CompileRequest req = *it;
        req.entry = entry;
        req.stage = sh::Stage::Fragment;
        const sh::CompileResult plain = compile_file(req);
        req.defines = {"JAGE_FORWARD_MOTION=1"};
        const sh::CompileResult motion = compile_file(req);
        req.defines = {"JAGE_FORWARD_DEPTH=1"};
        const sh::CompileResult depth = compile_file(req);
        JAGE_CHECK(plain.ok && motion.ok && depth.ok);
        if (!plain.ok || !motion.ok || !depth.ok) { std::printf("    %s %s did not compile\n", file, entry); continue; }
        // the depth form writes the linear depth at location 1; the sky writes none there, its depth is the target's clear value
        const std::vector<std::uint32_t> depth_locations = std::string_view(file) == "skybox.slang" ? std::vector<std::uint32_t>{0} : std::vector<std::uint32_t>{0, 1};
        const bool held = fragment_output_locations(plain.code) == std::vector<std::uint32_t>{0} && fragment_output_locations(motion.code) == std::vector<std::uint32_t>{0, 1, 2} &&
                          fragment_output_locations(depth.code) == depth_locations;
        if (!held) std::printf("    %s %s: %zu outputs, %zu with the motion targets, %zu with the depth target\n", file, entry, fragment_output_locations(plain.code).size(), fragment_output_locations(motion.code).size(), fragment_output_locations(depth.code).size());
        JAGE_CHECK(held);
    }
}

namespace {
// The component count of a fragment's Output variable at `location` (0: none, or not a vector).
std::uint32_t output_components(const std::vector<std::uint8_t>& code, std::uint32_t location) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::map<std::uint32_t, std::uint32_t> variable_type, pointee, vector_size, locations;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t op = w[at] & 0xFFFFu;
        if (op == 59 && w[at + 3] == 3) variable_type[w[at + 2]] = w[at + 1];  // OpVariable, StorageClass Output
        if (op == 32) pointee[w[at + 1]] = w[at + 3];                          // OpTypePointer
        if (op == 23) vector_size[w[at + 1]] = w[at + 3];                      // OpTypeVector
        if (op == 71 && w[at + 2] == 30) locations[w[at + 1]] = w[at + 3];     // OpDecorate Location
    }
    for (const auto& [id, at] : locations) {
        if (at != location || !variable_type.contains(id)) continue;
        const auto p = pointee.find(variable_type[id]);
        if (p == pointee.end()) return 0;
        const auto v = vector_size.find(p->second);
        return v == vector_size.end() ? 0u : v->second;
    }
    return 0;
}
}  // namespace

// Bug: play entries carried the debug views (Terrain Lit's spilled 1.2 KiB of scratch per thread that an M1 driver wired, 196 MiB, in the frame
// the first terrain drew); only the Debug entries and the variants with kLitDebug, which a frame with a debug view draws, carry them.
JAGE_TEST(compile, no_play_entry_carries_a_debug_view) {
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Metal);
    std::set<std::pair<std::string, std::string>> declared;
    for (const sh::CompileRequest& r : library) declared.emplace(p::file_name(r.source_path), r.entry);
    // the generic entries whose kLitDebug bit compiles the views in: every bit, and every bit but kLitDebug
    const std::set<std::string> kDebugBit = {"fsLit", "fsGroundSplatLit", "fsImpostor", "fsHlod"};
    std::size_t play = 0, debug = 0;
    std::vector<sh::CompileRequest> requests;
    std::vector<bool> expected;
    const auto ask = [&](sh::CompileRequest req, const std::string& entry, bool expect) {
        req.entry = entry;
        requests.push_back(std::move(req));
        expected.push_back(expect);
    };
    const auto carries = [](const sh::CompileRequest& req, const sh::CompileResult& r, bool expect) {
        const std::string& entry = req.entry;
        const bool has = r.ok && std::string(r.code.begin(), r.code.end()).find("debug_color") != std::string::npos;
        if (!r.ok) std::printf("    %s %s did not compile\n", std::string(p::file_name(req.source_path)).c_str(), entry.c_str());
        else if (has != expect) std::printf("    %s %s %s the debug views\n", std::string(p::file_name(req.source_path)).c_str(), entry.c_str(), has ? "carries" : "lacks");
        return r.ok && has == expect;
    };
    for (const sh::CompileRequest& r : swept(library)) {
        if (r.stage != sh::Stage::Fragment) continue;
        const std::string file(p::file_name(r.source_path));
        const std::string base = r.entry.substr(0, r.entry.find('<'));
        // a Debug entry is the twin of a play entry of its file; a pass of its own named so (post_exposure's fsDebug) is neither
        if (base.size() > 5 && base.ends_with("Debug")) {
            if (!declared.contains({file, base.substr(0, base.size() - 5)})) continue;
            ask(r, r.entry, true);
            ++debug;
            continue;
        }
        const bool generic = base.size() != r.entry.size();
        ask(r, generic ? base + "<" + std::to_string(2147483647u & ~(1u << 17)) + ">" : r.entry, false);
        ++play;
        if (generic && kDebugBit.contains(base)) {
            ask(r, r.entry, true);
            ++debug;
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) JAGE_CHECK(carries(requests[i], results[i], expected[i]));
    std::printf("    %zu play entries without the views, %zu Debug entries and variants with them\n", play, debug);
    JAGE_CHECK(jage::test::sanitized() ? play > 20 : play > 100 && debug == 9);
}

// The straight shadow edges' search triples the price of a lit copy on one Windows card: only a variant that asks for it holds it.
JAGE_TEST(compile, a_lit_fragment_holds_the_straight_shadow_edges_search_only_where_it_is_asked) {
    const std::set<std::pair<std::string, std::string>> kLit = {{"lit.slang", "fsLit"}, {"lit.slang", "fsMain"}, {"ground_splat.slang", "fsGroundSplatLit"}, {"terrain_lit.slang", "fsMain"},
                                                                {"terrain_cdlod.slang", "fsTerrain"}, {"impostor.slang", "fsImpostor"}, {"hlod.slang", "fsHlod"}, {"particles.slang", "fsMain"}};
    std::vector<sh::CompileRequest> requests;
    for (const sh::CompileRequest& r : sh::library_requests(sh::Target::Metal)) {
        const std::string base = r.entry.substr(0, r.entry.find('<'));
        if (r.stage != sh::Stage::Fragment || !kLit.contains({std::string(p::file_name(r.source_path)), base})) continue;
        requests.push_back(r);
        if (base.size() != r.entry.size()) requests.back().entry = base + "<" + std::to_string(2147483647u & ~(1u << 17 | 1u << 24 | 1u << 25)) + ">";  // every path but the debug views and the fixed kernels
        requests.push_back(requests.back());
        requests.back().defines.push_back("JAGE_STRAIGHT_EDGES=1");
    }
    JAGE_CHECK(requests.size() == 2 * kLit.size());
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const std::string code(results[i].code.begin(), results[i].code.end());
        const bool has = code.find("shadow_straight_edge") != std::string::npos;
        std::printf("    %s %s%s: %zu bytes of Metal text, the search %s\n", std::string(p::file_name(requests[i].source_path)).c_str(), requests[i].entry.c_str(), i % 2 != 0 ? " with straight edges" : "", code.size(), has ? "in it" : "not in it");
        JAGE_CHECK(results[i].ok && has == (i % 2 != 0));
    }
}

namespace {
// Shared debug-group count and 9-entry selector pinned against lighting.slang for both cross-target and DXIL budget tests.
constexpr unsigned kDebugViewGroupCount = 7u;

std::vector<sh::CompileRequest> debug_fragment_requests(sh::Target target, std::vector<unsigned>& groups, std::size_t& debug_entries) {
    const std::vector<sh::CompileRequest> library = sh::library_requests(target);
    std::set<std::pair<std::string, std::string>> declared;
    for (const sh::CompileRequest& r : library) declared.emplace(p::file_name(r.source_path), r.entry);
    const std::set<std::string> kDebugBit = {"fsLit", "fsGroundSplatLit", "fsImpostor", "fsHlod"};
    std::vector<sh::CompileRequest> requests;
    debug_entries = 0;
    for (const sh::CompileRequest& r : swept(library)) {
        if (r.stage != sh::Stage::Fragment) continue;
        const std::string file(p::file_name(r.source_path));
        const std::string base = r.entry.substr(0, r.entry.find('<'));
        const bool fixed_debug = base.size() > 5u && base.ends_with("Debug") && declared.contains({file, base.substr(0, base.size() - 5u)});
        const bool generic_debug = base.size() != r.entry.size() && kDebugBit.contains(base);
        if (!fixed_debug && !generic_debug) continue;
        ++debug_entries;
        for (unsigned g = 0u; g < kDebugViewGroupCount; ++g) {
            sh::CompileRequest req = r;
            if (g != 0u) req.defines.push_back("JAGE_DEBUG_GROUP=" + std::to_string(g));
            req.defines.push_back("JAGE_STRAIGHT_EDGES=1");  // the larger of the two shadow forms
            requests.push_back(std::move(req));
            groups.push_back(g);
        }
    }
    return requests;
}
}  // namespace

// Every Debug entry across every JAGE_DEBUG_GROUP compiles clean on Metal, SPIR-V and GLSL.
JAGE_TEST(compile, every_debug_view_group_compiles_clean) {
    const sh::Target targets[] = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Glsl};
    std::vector<sh::CompileRequest> requests;
    std::vector<unsigned> groups;
    for (const sh::Target target : targets) {
        std::size_t entries = 0;
        std::vector<sh::CompileRequest> part = debug_fragment_requests(target, groups, entries);
        JAGE_CHECK(jage::test::sanitized() ? entries > 0u : entries == 9u);
        requests.insert(requests.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    std::vector<sh::CompileResult> results;
    {
        const jage::jobs::ScopedStart own_jobs;
        results = sh::compile_batch(requests);
    }
    std::size_t failed = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (results[i].ok) continue;
        std::printf("    %s %s group %u (%s) failed: %s\n", std::string(p::file_name(requests[i].source_path)).c_str(), requests[i].entry.c_str(),
                    groups[i], std::string(sh::target_name(requests[i].target)).c_str(), results[i].diagnostics.c_str());
        ++failed;
    }
    std::printf("    %zu debug stages compiled across Metal, SPIR-V and GLSL (%zu failed)\n", requests.size(), failed);
    JAGE_CHECK(failed == 0);
}

// The forward fragments' motion output is four channels at location 1 (rg motion, b cell marker, a the reactive value of manual 15,
// "Temporal anti-aliasing"), whatever the target's format; the skinned velocity pass writes two.
JAGE_TEST(vulkan, the_forward_fragments_write_four_motion_channels) {
    const char* const kForward[][2] = {{"lit.slang", "fsMain"}, {"lit.slang", "fsLit<0>"}, {"ground_splat.slang", "fsGroundSplat"}, {"ground_splat.slang", "fsGroundSplatLit<0>"},
                                       {"particles.slang", "fsMain"}, {"terrain_lit.slang", "fsMain"}, {"impostor.slang", "fsImpostor<0>"}, {"hlod.slang", "fsHlod<0>"},
                                       {"skybox.slang", "fsSky"}, {"water.slang", "fsMain0"},
                                       {"terrain_cdlod.slang", "fsTerrain"}};
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Spirv);
    std::size_t four = 0;
    for (const auto& [file, entry] : kForward) {
        const auto it = std::find_if(library.begin(), library.end(), [&](const sh::CompileRequest& r) { return p::file_name(r.source_path) == file; });
        JAGE_CHECK(it != library.end());
        if (it == library.end()) continue;
        sh::CompileRequest req = *it;
        req.entry = entry;
        req.stage = sh::Stage::Fragment;
        req.defines = {"JAGE_FORWARD_MOTION=1"};
        const sh::CompileResult motion = compile_file(req);
        JAGE_CHECK(motion.ok);
        if (!motion.ok) continue;
        const std::uint32_t n = output_components(motion.code, 1);
        if (n != 4) std::printf("    %s %s: %u motion channels\n", file, entry, n);
        if (n == 4) ++four;
    }
    const auto skinned = std::find_if(library.begin(), library.end(), [](const sh::CompileRequest& r) { return p::file_name(r.source_path) == "skinned_velocity.slang" && r.stage == sh::Stage::Fragment; });
    JAGE_CHECK(skinned != library.end());
    std::uint32_t skinned_channels = 0;
    if (skinned != library.end()) {
        const sh::CompileResult r = compile_file(*skinned);
        JAGE_CHECK(r.ok);
        if (r.ok) skinned_channels = output_components(r.code, 0);
    }
    std::printf("    %zu of %zu forward fragments write four motion channels; the skinned velocity pass writes %u\n", four, std::size(kForward), skinned_channels);
    JAGE_CHECK(four == std::size(kForward));
    JAGE_CHECK(skinned_channels == 2);
}

// Bug: a Mali driver hoists a table read above its caller's sentinel test (fog_sky_view != 0xFFFFFFFF) and loses the device reading
// entry 0xFFFFFFFF; every read of a handle table in every engine entry is masked into the table's fixed size.
JAGE_TEST(vulkan, every_handle_table_read_of_an_engine_entry_is_masked_into_its_table) {
    const std::vector<sh::CompileRequest> requests = swept(sh::library_requests(sh::Target::Spirv));
    std::size_t reading = 0;
    for (const sh::CompileRequest& req : requests) {
        const sh::CompileResult r = compile_file(req);
        JAGE_CHECK(r.ok);
        if (!r.ok) continue;
        const std::vector<std::string> bad = unmasked_table_reads(r.code);
        for (const std::string& b : bad) std::printf("    %s %s: %s\n", req.source_path.c_str(), req.entry.c_str(), b.c_str());
        JAGE_CHECK(bad.empty());
        const SpirvLayout l = spirv_layout(r.code);
        if (std::any_of(l.descriptors.begin(), l.descriptors.end(), [](const auto& d) { return d.first == sh::kVulkanTableSet; })) ++reading;
    }
    std::printf("    %zu of %zu engine entry points read a handle table\n", reading, requests.size());
    JAGE_CHECK(jage::test::sanitized() ? reading * 100 > requests.size() * 15 : reading > 50);
}

// Bug: Slang writes a vector select on one bool condition, which SPIR-V allows from 1.4 only (water.slang); the Vulkan pass splats the condition.
namespace {
// The atomics and barriers of a SPIR-V module whose memory scope is Device or CrossDevice: what a Vulkan device without
// vulkanMemoryModelDeviceScope cannot take in a module of the Vulkan memory model.
std::vector<std::string> device_scope_uses(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::map<std::uint32_t, std::uint32_t> constants;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16)
        if ((w[at] & 0xFFFFu) == 43 && (w[at] >> 16) == 4) constants[w[at + 2]] = w[at + 3];  // OpConstant of 32 bits
    std::vector<std::string> out;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t op = w[at] & 0xFFFFu, count = w[at] >> 16;
        std::vector<std::uint32_t> scopes;
        if (op == 224 && count >= 3) scopes = {w[at + 1], w[at + 2]};           // OpControlBarrier: execution and memory scope
        else if (op == 225 && count >= 2) scopes = {w[at + 1]};                 // OpMemoryBarrier
        else if (op == 228 && count >= 3) scopes = {w[at + 2]};                 // OpAtomicStore
        else if (op >= 227 && op <= 242 && count >= 5) scopes = {w[at + 4]};    // the other atomics: result type, result, pointer, scope
        for (const std::uint32_t id : scopes)
            if (!constants.contains(id) || constants[id] <= 1u) out.push_back("op " + std::to_string(op) + " scope " + (constants.contains(id) ? std::to_string(constants[id]) : std::string("not constant")));
    }
    return out;
}
}  // namespace

// Every engine entry runs on a Vulkan device without vulkanMemoryModelDeviceScope (phones): no atomic or barrier at Device scope.
JAGE_TEST(vulkan, no_engine_entry_needs_a_device_scope_atomic_or_barrier) {
    std::size_t checked = 0;
    const std::vector<sh::CompileRequest> requests = swept(sh::library_requests(sh::Target::Spirv));
    for (const sh::CompileRequest& req : requests) {
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) continue;
        ++checked;
        const std::vector<std::string> uses = device_scope_uses(r.code);
        if (!uses.empty()) std::printf("    %s %s: %zu device-scope uses, first %s\n", std::string(p::file_name(req.source_path)).c_str(), req.entry.c_str(), uses.size(), uses[0].c_str());
        JAGE_CHECK(uses.empty());
    }
    std::printf("    %zu engine entries checked\n", checked);
    JAGE_CHECK(jage::test::sanitized() ? checked * 100 > requests.size() * 45 : checked > 150);
}

// Device scope for the FSR depth minimum needs the device capability.
JAGE_TEST(vulkan, the_fsr_depth_minimum_names_device_scope_only_with_its_define) {
    std::optional<sh::CompileRequest> found;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::Spirv))
        if (p::file_name(req.source_path) == "fsr3_prepare_inputs.slang" && req.entry == "csPrepareInputs") found = req;
    JAGE_CHECK(found.has_value());
    if (!found) return;
    found->disabled_warnings = {"15205"};
    const sh::CompileResult workgroup = compile_file(*found);
    found->defines = {"FSR3_DEVICE_SCOPE_ATOMICS=1"};
    const sh::CompileResult device = compile_file(*found);
    std::string diag;
    JAGE_CHECK(workgroup.ok && device.ok && sh::validate_spirv(device.code, diag));
    if (!workgroup.ok || !device.ok) return;
    const std::vector<std::string> without = device_scope_uses(workgroup.code), with = device_scope_uses(device.code);
    std::printf("    device-scope uses: %zu without the define, %zu with it\n", without.size(), with.size());
    JAGE_CHECK(without.empty() && with.size() == 1);
}

// Bug: scene_clipmap_reach.slang shifted a scalar by a vector, which GLSL has no operator for, so the text did not compile
JAGE_TEST(vulkan, a_glsl_text_shifts_no_scalar_by_a_vector) {
    std::size_t seen = 0;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::Glsl, {})) {
        if (p::file_name(req.source_path) != "scene_clipmap_reach.slang") continue;
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        for (std::size_t at = text.find(">> uvec4("); at != std::string_view::npos; at = text.find(">> uvec4(", at + 1)) {
            ++seen;
            const std::string_view line = text.substr(text.rfind('\n', at) + 1, at - text.rfind('\n', at) - 1);
            if (line.find("uvec4(") == std::string_view::npos) std::printf("    a scalar is shifted: %.*s\n", static_cast<int>(line.size()), line.data());
            JAGE_CHECK(line.find("uvec4(") != std::string_view::npos);
        }
    }
    JAGE_CHECK(seen > 0);
}
// A vertex stage declares its position invariant in Vulkan's SPIR-V, the GLSL ES text and the Metal text.
JAGE_TEST(vulkan, a_vertex_stage_declares_its_position_invariant) {
    auto lit_vertex = [](sh::Target target, std::string_view profile) {
        for (sh::CompileRequest req : sh::library_requests(target, profile)) {
            if (p::file_name(req.source_path) != "lit.slang" || req.entry != "vsMain") continue;
            const sh::CompileResult r = compile_file(req);
            if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
            return r;
        }
        return sh::CompileResult{};
    };
    const sh::CompileResult spirv = lit_vertex(sh::Target::Spirv, {});
    std::string diag;
    JAGE_CHECK(spirv.ok && sh::validate_spirv(spirv.code, diag));
    std::vector<std::uint32_t> w(spirv.code.size() / 4);
    if (!w.empty()) std::memcpy(w.data(), spirv.code.data(), w.size() * 4);
    std::set<std::uint32_t> positions, invariant;
    std::size_t invariants = 0;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t count = w[at] >> 16, op = w[at] & 0xFFFFu;
        if (op == 71 && count == 4 && w[at + 2] == 11 && w[at + 3] == 0) positions.insert(w[at + 1]);  // OpDecorate BuiltIn Position
        if (op == 71 && count == 3 && w[at + 2] == 18) { invariant.insert(w[at + 1]); ++invariants; }   // OpDecorate Invariant
    }
    std::printf("    spirv: %zu Position outputs, %zu Invariant decorations\n", positions.size(), invariants);
    JAGE_CHECK(positions.size() == 1 && invariants == 1 && invariant == positions);
    auto count_of = [](const sh::CompileResult& r, std::string_view needle) {
        const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        std::size_t n = 0;
        for (std::size_t at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + 1)) ++n;
        return n;
    };
    const sh::CompileResult gles = lit_vertex(sh::Target::GlslEs, sh::kSlotsProfile);
    const sh::CompileResult metal = lit_vertex(sh::Target::Metal, {});
    std::printf("    glsl-es: %zu times invariant gl_Position, metal: %zu times invariant\n", count_of(gles, "invariant gl_Position;"), count_of(metal, "[[position, invariant]]"));
    JAGE_CHECK(gles.ok && count_of(gles, "invariant gl_Position;") == 1);
    JAGE_CHECK(metal.ok && count_of(metal, "[[position, invariant]]") == 1 && count_of(metal, "[[position]]") == 0);
}

JAGE_TEST(compile, a_centroid_input_is_read_at_the_covered_part_on_metal_too) {
    const jage::test::TempDir dir("shaders-centroid", false);
    const std::string path = p::join(dir.path(), "centroid.slang");
    JAGE_CHECK(p::create_directories(dir.path()) && p::write_text(path, "struct V { centroid float4 position : SV_Position; centroid float3 normal : NORMAL; float2 uv : TEXCOORD0; };\n"
                                   "[shader(\"fragment\")] float4 fsMain(V i) : SV_Target { return float4(i.normal, i.uv.x + i.position.x); }\n"));
    const auto text_of = [&](sh::Target target, bool guard) {
        sh::CompileRequest req;
        req.source_path = path;
        req.stage = sh::Stage::Fragment;
        req.entry = "fsMain";
        req.target = target;
        req.metal_quad_guard = guard ? sh::MetalQuadGuard::On : sh::MetalQuadGuard::Off;
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        return r.ok ? std::string(r.code.begin(), r.code.end()) : std::string();
    };
    for (const bool guard : {false, true}) {
        const std::string metal = text_of(sh::Target::Metal, guard);
        JAGE_CHECK(metal.find("[[centroid_perspective]] float3 normal") != std::string::npos);
        JAGE_CHECK(metal.find("[[center_perspective]] float3") == std::string::npos);
    }
    JAGE_CHECK(text_of(sh::Target::Hlsl, false).find("centroid float3 normal") != std::string::npos);
    JAGE_CHECK(text_of(sh::Target::GlslEs, false).find("centroid in") != std::string::npos);
}

// Lit and the far-field meshes read the position at the covered part and keep the centre's value beside it for derivatives and depth
JAGE_TEST(compile, lit_reads_the_world_position_at_the_covered_part_and_its_derivatives_at_the_centre) {
    const std::string lib = sh::engine_library_path();
    struct Stage { const char* file; const char* entry; const char* covered; const char* centre; };
    for (const Stage& stage : {Stage{"lit.slang", "fsMain", "world_position", "world_centre"}, Stage{"lit.slang", "fsLit<12416>", "world_position", "world_centre"}, Stage{"hlod.slang", "fsHlod<12416>", "covered_position", "world_position"}}) {
        sh::CompileRequest req;
        req.source_path = p::join(p::join(lib, "renderer"), stage.file);
        req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Metal;
        req.entry = stage.entry;
        req.defines = {"JAGE_COVERED_INPUTS=1"};
        const sh::CompileResult r = compile_file(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        const std::string centroid = "[[centroid_perspective]] float3 ";
        JAGE_CHECK(text.find(centroid + stage.covered) != std::string_view::npos);
        JAGE_CHECK(text.find(std::string("float3 ") + stage.centre) != std::string_view::npos && text.find(centroid + stage.centre) == std::string_view::npos);
    }
}

// A frame without a scene clipmap draws forward programs that hold nothing of its lookup, in Lit, the ground splat, a shader graph and the terrain (manual 15, "The form without a clipmap").
JAGE_TEST(compile, a_forward_program_of_a_frame_without_a_clipmap_holds_no_lookup) {
    const std::string lib = sh::engine_library_path();
    const jage::test::TempDir dir("shaders-no-clipmap", false);
    const std::string graph = p::join(dir.path(), "graph.slang");
    JAGE_CHECK(p::create_directories(dir.path()) && p::write_text(graph, "import shadergraph;\n[shader(\"fragment\")] float4 fsMain(SGVaryings i) : SV_Target { return float4(sg_baked_gi(i.world_position, i.world_normal, uint2(0u, 0u), float2(0.0, 0.0), float2(0.0, 0.0), false), 1.0); }\n"));
    struct Program { const char* file; const char* entry; };
    std::vector<sh::CompileRequest> requests;
    constexpr sh::Target kTargets[] = {sh::Target::Metal, sh::Target::Hlsl};
    const Program programs[] = {{"lit.slang", "fsLit<12416>"}, {"ground_splat.slang", "fsGroundSplat"}, {"terrain_cdlod.slang", "fsTerrain"}, {"water.slang", "fsMain1"}, {"", "fsMain"}};
    for (const Program& program : programs) for (const sh::Target target : kTargets) for (const bool without : {false, true}) {
        sh::CompileRequest& req = requests.emplace_back();
        req.source_path = *program.file != 0 ? p::join(p::join(lib, "renderer"), program.file) : graph;
        req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.stage = sh::Stage::Fragment;
        req.target = target;
        req.entry = program.entry;
        if (without) req.defines = {"JAGE_NO_CLIPMAP=1"};
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); i += 2) {
        std::size_t bytes[2] = {};
        bool reads[2] = {};
        for (std::size_t form = 0; form < 2; ++form) {
            const sh::CompileResult& r = results[i + form];
            if (!r.ok) std::printf("    %s: %s\n", requests[i + form].entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            bytes[form] = r.code.size();
            // the camera block names the levels in every program; a cell's word is the lookup's alone
            reads[form] = std::string_view(reinterpret_cast<const char*>(r.code.data()), r.code.size()).find("reach_word") != std::string_view::npos;
        }
        std::printf("    %s %s, %s: %zu bytes with the lookup, %zu without\n", std::string(p::file_name(requests[i].source_path)).c_str(), requests[i].entry.c_str(), std::string(sh::target_name(requests[i].target)).c_str(), bytes[0], bytes[1]);
        JAGE_CHECK(reads[0] && !reads[1] && bytes[1] < bytes[0]);
    }
}

// The light forms leave out the code of what their world lacks (manual 15, "The light forms").
JAGE_TEST(compile, a_light_form_holds_no_code_of_the_effects_its_world_lacks) {
    const std::string lib = sh::engine_library_path();
    struct Form { const char* name; std::vector<std::string> defines; bool effects, sun, penumbra; };
    const Form forms[] = {{"full", {}, true, true, true}, {"sun", {"JAGE_PLAIN_LIGHTS=1"}, false, true, true}, {"lean", {"JAGE_PLAIN_LIGHTS=1", "JAGE_NO_SUN_SHADOW=1"}, false, false, true}, {"lean without penumbra", {"JAGE_PLAIN_LIGHTS=1", "JAGE_NO_SUN_SHADOW=1", "JAGE_NO_PENUMBRA=1"}, false, false, false}};
    std::vector<sh::CompileRequest> requests;
    constexpr sh::Target kTargets[] = {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Spirv};
    for (const sh::Target target : kTargets) for (const Form& form : forms) {
        sh::CompileRequest& req = requests.emplace_back();
        req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
        req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.stage = sh::Stage::Fragment;
        req.target = target;
        req.entry = "fsLit<12416>";
        req.defines = form.defines;
        req.defines.emplace_back("JAGE_NO_CLIPMAP=1");
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); i += std::size(forms)) {
        for (std::size_t f = 0; f < std::size(forms); ++f) {
            const sh::CompileResult& r = results[i + f];
            if (!r.ok) std::printf("    %s: %s\n", forms[f].name, r.diagnostics.c_str());
            const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
            std::printf("    %s, %s: %zu bytes\n", std::string(sh::target_name(requests[i].target)).c_str(), forms[f].name, r.code.size());
            JAGE_CHECK(r.ok && (f == 0 || r.code.size() < results[i + f - 1].code.size()));
            if (requests[i].target == sh::Target::Spirv) continue;  // names nothing
            const auto names = [&](const char* function) { return text.find(function) != std::string_view::npos; };
            JAGE_CHECK(names("traced_reflection") == forms[f].effects && names("sample_bindless_array_level") == forms[f].effects);
            JAGE_CHECK(names("shadow_level_at") == forms[f].sun && names("shadow_punctual_penumbra") == forms[f].penumbra);
        }
    }
}

// Bug: the inputs of several samples a pixel stood in the programs of one sample too, which gain nothing by them: a tenth of the depth-normals pass and 2 ms of a frame at 2560 x 1440.
JAGE_TEST(compile, programs_without_covered_inputs_hold_no_centroid_and_no_second_position) {
    const std::string lib = sh::engine_library_path();
    const jage::test::TempDir dir("shaders-covered-inputs", false);
    const std::string graph = p::join(dir.path(), "graph.slang");
    // a mesh graph's own varyings, as the generated files read them
    JAGE_CHECK(p::create_directories(dir.path()) && p::write_text(graph, "import shadergraph;\n[shader(\"fragment\")] float4 fsMain(SGVaryings i) : SV_Target { return float4(i.world_position + i.world_normal + i.world_tangent.xyz, i.view_depth); }\n"));
    const auto count_of = [](std::string_view text, std::string_view word) {
        std::size_t n = 0;
        for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + word.size())) ++n;
        return n;
    };
    // OpDecorate and OpMemberDecorate with Centroid
    const auto centroids_of = [](const std::vector<std::uint8_t>& code) {
        std::vector<std::uint32_t> words(code.size() / 4);
        std::memcpy(words.data(), code.data(), words.size() * 4);
        std::size_t n = 0;
        for (std::size_t at = 5; at < words.size() && (words[at] >> 16) != 0; at += words[at] >> 16) {
            const std::uint32_t op = words[at] & 0xFFFFu, decoration = op == 71u ? 2u : op == 72u ? 3u : 0u;
            if (decoration != 0 && at + decoration < words.size() && words[at + decoration] == 16u) ++n;
        }
        return n;
    };
    struct Stage { const char* file; const char* entry; sh::Stage stage; bool form = true; };
    for (const Stage& s : {Stage{"lit.slang", "vsLit<0>", sh::Stage::Vertex}, Stage{"lit.slang", "fsLit<0>", sh::Stage::Fragment}, Stage{"lit.slang", "fsLitDepthNormals<0>", sh::Stage::Fragment}, Stage{"hlod.slang", "fsHlod<0>", sh::Stage::Fragment},
                           Stage{"ground_splat.slang", "fsGroundSplat", sh::Stage::Fragment, false}, Stage{"plain_lit_plants.slang", "fsPlainPlants", sh::Stage::Fragment}, Stage{"", "fsMain", sh::Stage::Fragment}}) {
        const std::string name = std::string(*s.file != 0 ? s.file : "a graph") + " " + s.entry;
        for (const sh::Target target : {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Spirv}) {
            std::string made[2];
            for (const bool covered : {false, true}) {
                if (covered && (target != sh::Target::Metal || !s.form)) continue;
                sh::CompileRequest req;
                req.source_path = *s.file != 0 ? p::join(p::join(lib, "renderer"), s.file) : graph;
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = s.stage;
                req.target = target;
                req.entry = s.entry;
                if (covered) req.defines = {"JAGE_COVERED_INPUTS=1"};
                const sh::CompileResult r = compile_file(req);
                if (!r.ok) std::printf("    %s %s: %s\n", name.c_str(), std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
                JAGE_CHECK(r.ok);
                if (!r.ok) continue;
                std::string& text = made[covered ? 1 : 0];
                text.assign(r.code.begin(), r.code.end());
                const std::size_t inside = target == sh::Target::Spirv ? centroids_of(r.code) : count_of(text, "centroid");
                const std::size_t second = count_of(text, "world_centre") + count_of(text, "covered_position") + count_of(text, "world_position_depth");
                const bool right = covered ? s.stage == sh::Stage::Vertex || inside != 0 : inside == 0 && second == 0;
                if (!right) std::printf("    %s %s: %zu centroid inputs and %zu mentions of a second position in the program of %s\n", name.c_str(), std::string(sh::target_name(target)).c_str(), inside, second, covered ? "several samples" : "one sample");
                JAGE_CHECK(right);
            }
            JAGE_CHECK(made[1].empty() || made[0] != made[1]);
        }
    }
}

JAGE_TEST(vulkan, a_vector_select_on_one_condition_is_valid_spirv_1_3) {
    const jage::test::TempDir base_tmp_27("shaders-vulkan-select", false);
    const std::string& base = base_tmp_27.path();
    JAGE_CHECK(p::create_directories(base));
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(p::join(base, "cache"));
    JAGE_CHECK(p::write_text(p::join(base, "select.slang"), "struct Push { float4 a; float4 b; float c; float pad0; float pad1; float pad2; };\nConstantBuffer<Push> gPush;\n"
                                                             "[shader(\"fragment\")] float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return float4(select(uv.x > gPush.c, gPush.a.xyz, gPush.b.xyz), 1.0); }\n"));
    sh::CompileRequest req;
    req.source_path = p::join(base, "select.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    const sh::CompileResult r = compile_file(req);
    if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
    std::string diag;
    JAGE_CHECK(r.ok && spirv_layout(r.code).version == sh::kVulkanSpirvVersion && sh::validate_spirv(r.code, diag));
    sh::set_cache_directory(previous_cache);
    (void)p::remove_directory(base);
}

JAGE_TEST(targets, target_rows_keep_names_code_kinds_and_request_lines_together) {
    for (const sh::TargetInfo& info : sh::targets()) {
        sh::Target target = sh::Target::Spirv;
        JAGE_CHECK(sh::parse_target(info.name, target) && target == info.target);
        JAGE_CHECK(!info.file_suffix.empty() && !info.slang_target.empty() && !info.slang_profile.empty());
        JAGE_CHECK(sh::target_info(sh::target_for_code(info.code)).code == info.code);
        sh::CompileRequest req;
        req.source_path = p::join(sh::engine_library_path(), "probe.slang");
        req.target = info.target;
        sh::CompileRequest back;
        JAGE_CHECK(sh::parse_request_line(sh::request_line(req), back) && back.target == req.target);
    }
    sh::Target target = sh::Target::GlslEs;
    JAGE_CHECK(!sh::parse_target("invalid", target) && target == sh::Target::GlslEs);
    JAGE_CHECK(sh::parse_target("metal-spirv", target) && target == sh::Target::MetalViaSpirv);
    JAGE_CHECK(sh::target_for_graphics("") == nullptr && sh::target_for_graphics("unknown") == nullptr);
    JAGE_CHECK(sh::target_for_graphics("webgpu")->target == sh::Target::Wgsl);
    JAGE_CHECK(sh::target_for_graphics("webgl2")->target == sh::Target::GlslEs);
    JAGE_CHECK(static_cast<unsigned>(sh::Target::Glsl) == 5 && static_cast<unsigned>(sh::Target::Dxil) == 3);
    JAGE_CHECK(static_cast<unsigned>(jage::core::ShaderCode::Glsl) == 3 && static_cast<unsigned>(jage::core::ShaderCode::Dxil) == 2);
    JAGE_CHECK(sh::targets().size() == 9 && sh::parse_target("glsl-es-indexed", target) && target == sh::Target::GlslEsIndexed && static_cast<unsigned>(target) == 8);
    JAGE_CHECK(sh::target_for_code(jage::core::ShaderCode::GlslEsIndexed) == sh::Target::GlslEsIndexed && static_cast<unsigned>(jage::core::ShaderCode::GlslEsIndexed) == 7);
    JAGE_CHECK(sh::target_info(sh::Target::GlslEsIndexed).spirv_to_glsl_es && sh::target_info(sh::Target::GlslEsIndexed).indexed_slots && !sh::target_info(sh::Target::GlslEs).indexed_slots);
}

// The two GLSL ES forms of one entry have their own keys, and the indexed one's key inputs name its version string and define
JAGE_TEST(targets, the_two_glsl_es_forms_of_an_entry_have_their_own_keys) {
    sh::CompileRequest req;
    req.source_path = p::join(sh::engine_library_path(), "probe.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    sh::KeyInputs ladder, indexed;
    std::string error;
    JAGE_CHECK(sh::key_inputs(req, ladder, error));
    req.target = sh::Target::GlslEsIndexed;
    JAGE_CHECK(sh::key_inputs(req, indexed, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const auto value = [](const sh::KeyInputs& k, std::string_view name) {
        for (const sh::KeyInput& in : k.inputs) if (in.name == name) return in.value;
        return std::string("(none)");
    };
    std::printf("    glsl-es %s, glsl-es-indexed %s\n", sh::key_hex(ladder.key).c_str(), sh::key_hex(indexed.key).c_str());
    JAGE_CHECK(ladder.key != 0 && indexed.key != 0 && ladder.key != indexed.key);
    JAGE_CHECK(value(ladder, "glsl-es") == "glsl-es:310 slots:9" && value(indexed, "glsl-es") == "glsl-es:310 slots:9");
    JAGE_CHECK(value(ladder, "glsl-es-indexed") == "(none)" && value(indexed, "glsl-es-indexed") == "indexed:4 head:310+gpu_shader5");
    JAGE_CHECK(value(ladder, "define JAGE_SLOT_INDEXED") == "0" && value(indexed, "define JAGE_SLOT_INDEXED") == "1");
    JAGE_CHECK(value(indexed, "target") == "glsl-es-indexed" && value(indexed, "profile") == "slots");
}

// every entry of the engine library compiles for each desktop backend's target, so a program variant or a new entry that one backend
// refuses fails here (SPIR-V with validation: vulkan.every_engine_entry_compiles_to_valid_spirv_1_3_in_the_vulkan_layout)
JAGE_TEST(targets, every_engine_entry_compiles_for_metal_and_d3d12) {
#if defined(_WIN32)
    const sh::Target kTargets[] = {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Dxil};
#else
    const sh::Target kTargets[] = {sh::Target::Metal, sh::Target::Hlsl};
#endif
    for (const sh::Target target : kTargets) {
        const std::vector<sh::CompileRequest> library = sh::library_requests(target);
        const std::vector<sh::CompileRequest> requests = swept(library);
        std::size_t ok = 0;
        for (const sh::CompileRequest& req : requests) {
            const sh::CompileResult r = compile_file(req);
            if (!r.ok || r.code.empty()) std::printf("    %s %s %s:\n%s\n", std::string(sh::target_name(target)).c_str(), req.source_path.c_str(), req.entry.c_str(), r.diagnostics.c_str());
            if (r.ok && !r.code.empty()) ++ok;
        }
        std::printf("    %s: %zu of %zu engine entry points compiled\n", std::string(sh::target_name(target)).c_str(), ok, requests.size());
        JAGE_CHECK(library.size() > 150 && ok == requests.size());
        bool saw_ycbcr = false;
        for (const sh::CompileRequest& req : library) {
            if (req.source_path.find("external_image_ycbcr.slang") != std::string::npos && req.entry == "fsBackgroundYCbCrEncoded") saw_ycbcr = true;
        }
        JAGE_CHECK(saw_ycbcr);
    }
}

JAGE_TEST(targets, web_vertex_and_fragment_outputs_are_nonempty_and_deterministic) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_28("shader-web", false);
    const std::string& dir = dir_tmp_28.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string source = p::join(dir, "web.slang");
    JAGE_CHECK(p::write_text(source, R"(
[shader("vertex")]
float4 vsMain(float3 position : POSITION) : SV_Position { return float4(position, 1); }
[shader("fragment")]
float4 fsMain() : SV_Target { return float4(0.25, 0.5, 0.75, 1); }
)"));
    for (const sh::Target target : {sh::Target::Wgsl, sh::Target::GlslEs}) {
        for (const sh::Stage stage : {sh::Stage::Vertex, sh::Stage::Fragment}) {
            sh::CompileRequest req;
            req.source_path = source;
            req.target = target;
            req.stage = stage;
            req.entry = stage == sh::Stage::Vertex ? "vsMain" : "fsMain";
            sh::set_cache_directory(p::join(dir, "first"));
            const sh::CompileResult first = compile_file(req);
            sh::shutdown();
            sh::set_cache_directory(p::join(dir, "second"));
            const sh::CompileResult second = compile_file(req);
            if (!first.ok || !second.ok) std::printf("    %s %s: %s%s\n", sh::target_name(target).data(), req.entry.c_str(), first.diagnostics.c_str(), second.diagnostics.c_str());
            JAGE_CHECK(first.ok && second.ok && !first.code.empty() && !second.code.empty());
            JAGE_CHECK(!first.from_cache && !second.from_cache && first.key == second.key && first.code == second.code);
            const std::string code(first.code.begin(), first.code.end());
            if (target == sh::Target::Wgsl) JAGE_CHECK(code.find(stage == sh::Stage::Vertex ? "@vertex" : "@fragment") != std::string::npos);
            else JAGE_CHECK(code.starts_with("#version 300 es\n") && first.diagnostics.empty());
            const sh::CompileResult cached = compile_file(req);
            JAGE_CHECK(cached.ok && cached.from_cache && cached.code == first.code && cached.diagnostics == first.diagnostics);
            std::printf("    %s %s: %zu deterministic bytes\n", sh::target_name(target).data(), req.entry.c_str(), first.code.size());
        }
    }
    JAGE_CHECK(p::remove_directory(dir));
}

// WGSL has no conservative depth: the impostor entries write plain frag_depth there (manual 07, "Texture slots")
JAGE_TEST(targets, wgsl_impostor_entries_write_plain_depth) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp_29("wgsl-impostor", false);
    const std::string& dir = dir_tmp_29.path();
    JAGE_CHECK(p::create_directories(dir));
    sh::set_cache_directory(dir);
    const std::string lib = sh::engine_library_path();
    for (const char* entry : {"fsImpostor<0>", "fsImpostorDepthNormals<0>", "fsImpostorShadow<0>"}) {
        sh::CompileRequest req;
        req.source_path = p::join(lib, "renderer/impostor.slang");
        req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.entry = entry;
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Wgsl;
        const sh::CompileResult r = compile_file(req);
        const std::string code(r.code.begin(), r.code.end());
        if (!r.ok) std::printf("    %s: %s\n", entry, r.diagnostics.c_str());
        JAGE_CHECK(r.ok && code.find("@builtin(frag_depth)") != std::string::npos);
        // the position's centroid is D3D12's: WGSL takes no interpolation on a builtin
        JAGE_CHECK(code.find("@interpolate(perspective, centroid)") == std::string::npos);
    }
    JAGE_CHECK(p::remove_directory(dir));
}

JAGE_TEST(targets, impostor_fragment_entries_write_conservative_depth_on_every_target) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir_tmp("impostor-depth", false);
    JAGE_CHECK(p::create_directories(dir_tmp.path()));
    sh::set_cache_directory(dir_tmp.path());
    const std::string lib = sh::engine_library_path();
    std::vector<sh::Target> targets = {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Glsl, sh::Target::Spirv};
#if defined(_WIN32)
    targets.push_back(sh::Target::Dxil);
#endif
    for (const char* entry : {"fsImpostor<0>", "fsImpostorDepthNormals<0>", "fsImpostorShadow<0>", "fsImpostor<19>", "fsImpostorDepthNormals<19>", "fsImpostorShadow<19>"}) {
        for (const sh::Target target : targets) {
            sh::CompileRequest req;
            req.source_path = p::join(lib, "renderer/impostor.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.entry = entry;
            req.stage = sh::Stage::Fragment;
            req.target = target;
            const sh::CompileResult r = compile_file(req);
            if (!r.ok) std::printf("    %s %s: %s\n", sh::target_name(target).data(), entry, r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            if (!r.ok || target == sh::Target::Dxil) continue;
            // a camera's quad lies in front of the surface: a smaller depth on a reversed target; a light's map runs forward
            const bool less = sh::target_info(target).camera_depth_reversed && !std::string_view(entry).starts_with("fsImpostorShadow");
            bool conservative = false;
            if (target == sh::Target::Spirv) {
                // OpExecutionMode (16) with DepthGreater (14) or DepthLess (15)
                for (std::size_t i = 5 * 4; i + 12 <= r.code.size();) {
                    std::uint32_t w0 = 0, mode = 0;
                    std::memcpy(&w0, r.code.data() + i, 4);
                    const std::uint32_t words = w0 >> 16;
                    if ((w0 & 0xFFFFu) == 16u && words >= 3) { std::memcpy(&mode, r.code.data() + i + 8, 4); conservative = conservative || mode == (less ? 15u : 14u); }
                    i += static_cast<std::size_t>(std::max(words, 1u)) * 4;
                }
            } else {
                const std::string text(r.code.begin(), r.code.end());
                const char* marker = target == sh::Target::Metal ? (less ? "depth(less)" : "depth(greater)")
                                   : target == sh::Target::Hlsl  ? (less ? "SV_DepthLessEqual" : "SV_DepthGreaterEqual")
                                                                 : (less ? "depth_less" : "depth_greater");
                conservative = text.find(marker) != std::string::npos;
                if (target == sh::Target::Hlsl) {
                    // D3D12 needs the position input centroid: "centroid float4 <name> : SV_Position"
                    const std::size_t pos = text.find(" : SV_Position");
                    const std::size_t line = pos == std::string::npos ? std::string::npos : text.rfind('\n', pos);
                    JAGE_CHECK(pos != std::string::npos && text.substr(line + 1, pos - line - 1).find("centroid") != std::string::npos);
                }
            }
            std::printf("    %s %s: %s\n", sh::target_name(target).data(), entry, !conservative ? "no conservative depth" : less ? "conservative depth, less" : "conservative depth, greater");
            JAGE_CHECK(conservative);
        }
    }
    JAGE_CHECK(p::remove_directory(dir_tmp.path()));
}

// Capture-only Lit impostor entries stay out of library_requests (and packs) and compile on every desktop target under JAGE_IMPOSTOR_CAPTURE.
JAGE_TEST(targets, impostor_capture_entries_compile_for_desktop_targets_and_leave_packs) {
    const ScopedCacheDir restore_cache;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::Metal))
        JAGE_CHECK(req.entry != "vsImpostorCapture" && req.entry != "fsImpostorCapture");
    const jage::test::TempDir dir_tmp("impostor-capture-targets", false);
    JAGE_CHECK(p::create_directories(dir_tmp.path()));
    sh::set_cache_directory(dir_tmp.path());
    const std::string lib = sh::engine_library_path();
    std::vector<sh::Target> targets = {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Spirv};
#if defined(_WIN32)
    targets.push_back(sh::Target::Dxil);
#endif
    const std::pair<const char*, sh::Stage> kEntries[] = {
        {"vsImpostorCapture", sh::Stage::Vertex},
        {"fsImpostorCapture", sh::Stage::Fragment},
    };
    for (const auto& [entry, stage] : kEntries) {
        for (const sh::Target target : targets) {
            sh::CompileRequest req;
            req.source_path = p::join(lib, "renderer/lit.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.entry = entry;
            req.stage = stage;
            req.target = target;
            req.defines = {"JAGE_IMPOSTOR_CAPTURE=1"};
            const sh::CompileResult r = compile_file(req);
            if (!r.ok) std::printf("    %s %s: %s\n", sh::target_name(target).data(), entry, r.diagnostics.c_str());
            JAGE_CHECK(r.ok && !r.code.empty());
        }
    }
    JAGE_CHECK(p::remove_directory(dir_tmp.path()));
}

// Bug: Lit's shadow kernel gathered on Metal, and a gather there varied with the GPU's other work (manual 15, "Shadow filter reads").
JAGE_TEST(compile, the_metal_lit_fragment_reads_its_shadow_blocks_without_a_gather) {
    std::size_t seen = 0, gathers = 0;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::Metal)) {
        if (req.entry != "fsMain" || !req.source_path.ends_with("renderer/lit.slang")) continue;
        ++seen;
        const sh::CompileResult r = compile_file(req);
        JAGE_CHECK(r.ok);
        const std::string text(r.code.begin(), r.code.end());
        std::size_t n = 0;
        for (std::size_t at = text.find(".gather"); at != std::string::npos; at = text.find(".gather", at + 1)) ++n;
        std::printf("    renderer/lit.slang fsMain on metal (%zu defines): %zu bytes, %zu gathers\n", req.defines.size(), text.size(), n);
        gathers += n;
    }
    JAGE_CHECK(seen > 0 && gathers == 0);
}

JAGE_TEST(compile, only_the_reduced_terrain_reads_the_nine_texel_sun_window) {
    const std::string lib = sh::engine_library_path();
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Hlsl, sh::Target::Spirv}) {
        for (const bool reduced : {false, true}) {
            sh::CompileRequest req;
            req.source_path = p::join(lib, "renderer/terrain_cdlod.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.entry = "fsTerrain";
            req.stage = sh::Stage::Fragment;
            req.target = target;
            if (reduced) req.defines = {"JAGE_TERRAIN_REDUCED=1", "JAGE_TERRAIN_PCF=1"};
            const sh::CompileResult result = compile_file(req);
            if (!result.ok) std::printf("    %s\n", result.diagnostics.c_str());
            JAGE_CHECK(result.ok);
            if (!result.ok || target == sh::Target::Spirv) continue;
            const std::string code(result.code.begin(), result.code.end());
            const bool narrow = code.find("shadow_sun_narrow") != std::string::npos;
            std::printf("    %s reduced %d: narrow sun %d, %zu bytes\n", std::string(sh::target_name(target)).c_str(), reduced, narrow, code.size());
            JAGE_CHECK(narrow == reduced);
            if (target == sh::Target::Metal) JAGE_CHECK(code.find(".gather") == std::string::npos);
        }
    }
}

// Storage textures (manual 07, "Storage textures"): WTexture and RWTexture reflect as storage textures, Texture as a parameter texture; HLSL's u
// registers sit above the t registers; SPIR-V names no image format; the caps of 8 parameter and 4 storage textures; a profile without them.
JAGE_TEST(compile, storage_textures_reflect_by_kind_and_target_and_their_caps_hold) {
    const jage::test::TempDir dir_tmp_30("shader-storage", false);
    const std::string& dir = dir_tmp_30.path();
    const std::string shared_cache = sh::cache_directory();
    sh::set_cache_directory(dir);
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "storage_mip.slang");
    req.entry = "csDown";
    req.stage = sh::Stage::Compute;
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl}) {
        req.target = target;
        const sh::CompileResult res = compile_file(req);
        if (!res.ok) std::printf("    %s: %s\n", std::string(sh::target_name(target)).c_str(), res.diagnostics.c_str());
        JAGE_CHECK(res.ok);
        const sh::Binding* src = nullptr;
        const sh::Binding* dst = nullptr;
        for (const sh::Binding& b : res.bindings) { if (b.name == "gSrc") src = &b; if (b.name == "gDst") dst = &b; }
        JAGE_CHECK(src != nullptr && dst != nullptr);
        if (src == nullptr || dst == nullptr) continue;
        JAGE_CHECK(src->kind == sh::BindingKind::Texture && !src->writable && dst->kind == sh::BindingKind::StorageTexture && dst->writable);
        if (target == sh::Target::Hlsl) JAGE_CHECK(dst->slot >= sh::kDxilUavSlotOffset && src->slot < sh::kDxilUavSlotOffset);
        // the kind the shader declares, from a cold and a warm cache; a texture the entry never reads has none
        const sh::CompileResult warm = compile_file(req);
        JAGE_CHECK(warm.ok && warm.from_cache && warm.bindings.size() == res.bindings.size());
        const auto kind_in = [](const sh::CompileResult& r, std::string_view name) {
            for (const sh::Binding& b : r.bindings) if (b.name == name) return b.texture;
            return jage::core::TextureKind{};
        };
        const auto library = [&](const char* file, const char* entry) {
            sh::CompileRequest other = req;
            other.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), file);
            other.entry = entry;
            return compile_file(other);
        };
        const sh::CompileResult volume = library("storage_volume.slang", "csDown"), layers = library("storage_layers.slang", "csLayers"), integers = library("storage_read.slang", "csRead");
        using S = jage::core::TextureShape;
        using V = jage::core::TextureValue;
        JAGE_CHECK(kind_in(warm, "gSrc") == kind_in(res, "gSrc") && kind_in(warm, "gDst") == kind_in(res, "gDst"));
        JAGE_CHECK(kind_in(res, "gSrc").shape == S::Texture2D && kind_in(res, "gSrc").value == V::Float && kind_in(res, "gDst").shape == S::Texture2D && kind_in(res, "gDst").value == V::Float);
        JAGE_CHECK(kind_in(volume, "gSrc").shape == S::Texture3D && kind_in(volume, "gSrc").value == V::Float && kind_in(volume, "gDst").shape == S::Texture3D);
        JAGE_CHECK(kind_in(layers, "gLayers").shape == S::Texture2DArray && kind_in(layers, "gLayers").value == V::Uint && kind_in(integers, "gUint").shape == S::Texture2D && kind_in(integers, "gUint").value == V::Uint);
        if (target == sh::Target::Spirv) {
            // OpCapability StorageImageWriteWithoutFormat (56) and an OpTypeImage with Sampled 2 and Image Format Unknown
            const auto* w = reinterpret_cast<const std::uint32_t*>(res.code.data());
            const std::size_t n = res.code.size() / 4;
            bool capability = false, unknown = false;
            for (std::size_t i = 5; i < n && (w[i] >> 16) != 0; i += w[i] >> 16) {
                const std::uint32_t op = w[i] & 0xFFFFu;
                if (op == 17 && i + 1 < n && w[i + 1] == 56) capability = true;
                if (op == 25 && i + 8 < n && w[i + 7] == 2 && w[i + 8] == 0) unknown = true;
            }
            JAGE_CHECK(capability && unknown);
        }
    }
    const sh::CompileResult at = compile_test("storage_caps.slang", "csMain", sh::Stage::Compute, sh::Target::Spirv, "", {"TEXTURES=4", "STORAGE=4"});
    const sh::CompileResult nine = compile_test("storage_caps.slang", "csMain", sh::Stage::Compute, sh::Target::Metal, "", {"TEXTURES=5", "STORAGE=4"});
    const sh::CompileResult five = compile_test("storage_caps.slang", "csMain", sh::Stage::Compute, sh::Target::Hlsl, "", {"TEXTURES=4", "STORAGE=5"});
    if (!at.ok || nine.ok || five.ok) std::printf("    caps: %s%s%s\n", at.diagnostics.c_str(), nine.diagnostics.c_str(), five.diagnostics.c_str());
    JAGE_CHECK(at.ok && !nine.ok && nine.diagnostics.find("declares 9 parameter textures") != std::string::npos && !five.ok && five.diagnostics.find("5 of them storage textures") != std::string::npos);
    // a texture read and written names its format on every target, so Vulkan needs no read without one
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl}) {
        const sh::CompileResult rw = compile_test("storage_caps.slang", "csMain", sh::Stage::Compute, target, "", {"TEXTURES=3", "STORAGE=4", "RW_UNFORMATTED=1"});
        JAGE_CHECK(!rw.ok && rw.diagnostics.find("gReadWrite is a read-write texture without a format") != std::string::npos);
    }
    // a vertex stage that writes a storage texture fails on every target; one of the same module that does not compiles
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl}) {
        const sh::CompileResult quiet = compile_test("storage_caps.slang", "vsMain", sh::Stage::Vertex, target, "", {});
        const sh::CompileResult writes = compile_test("storage_caps.slang", "vsMain", sh::Stage::Vertex, target, "", {"VERTEX_WRITE=1"});
        if (!quiet.ok || writes.ok) std::printf("    vertex %s: %s%s\n", std::string(sh::target_name(target)).c_str(), quiet.diagnostics.c_str(), writes.diagnostics.c_str());
        JAGE_CHECK(quiet.ok && !writes.ok && writes.diagnostics.find("the vertex stage writes the storage texture gWrite0") != std::string::npos);
    }
    // the low profile has storage textures; a port's profile without them fails the shader that writes one, with its name
    req.target = sh::Target::Metal;
    req.profile = "low";
    JAGE_CHECK(compile_file(req).ok);
    p::add_platform_data(jage::core::json::Value(jage::core::json::Object{{"shader_limits", jage::core::json::Value(jage::core::json::Object{{"storage-test",
        jage::core::json::Value(jage::core::json::Object{{"storage_textures", jage::core::json::Value(false)}})}})}}));
    sh::set_cache_directory(p::join(dir, "storage-off"));  // a cold cache: the refusal after a fresh compile
    req.profile = "storage-test";
    const sh::CompileResult off = compile_file(req);
    if (off.ok) std::printf("    storage-test compiled\n");
    JAGE_CHECK(!off.ok && off.diagnostics.find("writes the storage textures gDst") != std::string::npos);
    // the rule is not in the key: an entry the cache holds for a profile that then loses storage textures is refused as well
    req.profile = "storage-warm";
    const sh::CompileResult on = compile_file(req);
    p::add_platform_data(jage::core::json::Value(jage::core::json::Object{{"shader_limits", jage::core::json::Value(jage::core::json::Object{{"storage-warm",
        jage::core::json::Value(jage::core::json::Object{{"storage_textures", jage::core::json::Value(false)}})}})}}));
    const sh::CompileResult cached = compile_file(req);
    if (!on.ok || cached.ok || !cached.from_cache) std::printf("    warm cache: on %d, cached %d from cache %d\n", on.ok ? 1 : 0, cached.ok ? 1 : 0, cached.from_cache ? 1 : 0);
    JAGE_CHECK(on.ok && cached.from_cache && !cached.ok && cached.diagnostics.find("writes the storage textures gDst") != std::string::npos);
    sh::set_cache_directory(shared_cache);
    JAGE_CHECK(p::remove_directory(dir));
}

#if JAGE_SHADER_COMPILER
// A background batch fills the cache beside the caller and says how far it is; a stop leaves what no thread had begun.
JAGE_TEST(compile, a_background_batch_fills_the_cache_beside_the_caller_and_a_stop_leaves_the_rest) {
    const jage::test::TempDir dir("shaders-background");
    const std::string source = p::join(dir.path(), "background.slang");
    JAGE_CHECK(p::write_text(source, "[shader(\"fragment\")] float4 fsMain(float4 pos : SV_Position) : SV_Target { return float4(VALUE, 0, 0, 1); }\n"));
    const auto requests = [&](int from, int count) {
        std::vector<sh::CompileRequest> out;
        for (int i = from; i < from + count; ++i) {
            sh::CompileRequest r;
            r.source_path = source; r.entry = "fsMain"; r.stage = sh::Stage::Fragment; r.target = sh::Target::Spirv;
            r.defines = {"VALUE=" + std::to_string(i)};
            r.search_paths = {dir.path()};
            out.push_back(r);
            out.push_back(std::move(r));  // asked twice, compiled once
        }
        return out;
    };
    const std::string saved = sh::cache_directory();
    sh::set_cache_directory(p::join(dir.path(), "cache"));
    const jage::jobs::ScopedStart pool;
    {
        sh::BackgroundBatch batch(requests(0, 24), "Prepare test shaders");
        const std::vector<jage::core::WorkState> work = jage::core::running_work();
        JAGE_CHECK(batch.total() == 24 && (batch.done() || (!work.empty() && work[0].title == "Prepare test shaders" && work[0].total == 24)));
        batch.wait();
        JAGE_CHECK(batch.done() && batch.compiled() == 24 && jage::core::running_work().empty());
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(sh::cache_directory(), files) && std::ranges::count_if(files, [](const p::FileInfo& f) { return f.name.ends_with(".bin"); }) == 24);
        for (const sh::CompileRequest& r : requests(0, 24)) { const sh::CompileResult c = sh::compile(r); if (!c.ok) std::printf("    %s\n", c.diagnostics.c_str()); JAGE_CHECK(c.ok); }
    }
    {
        sh::BackgroundBatch batch(requests(1000, 400), "Prepare test shaders");
        batch.stop();
        batch.wait();
        std::printf("    stopped after %zu of %zu\n", batch.compiled(), batch.total());
        JAGE_CHECK(batch.done() && batch.compiled() < 100 && jage::core::running_work().empty());
    }
    sh::set_cache_directory(saved);
}

namespace {
// The cache entries of a folder: name and bytes.
std::map<std::string, std::vector<std::uint8_t>> cache_entries(const std::string& folder, std::string_view ending = ".bin") {
    std::map<std::string, std::vector<std::uint8_t>> out;
    std::vector<p::FileInfo> files;
    if (!p::list_directory(folder, files)) return out;
    for (const p::FileInfo& f : files) {
        if (f.directory || !f.name.ends_with(ending)) continue;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(folder, f.name), bytes));
        out.emplace(f.name, std::move(bytes));
    }
    return out;
}

// The stages whose check is still to come.
std::map<std::string, std::vector<std::uint8_t>> unchecked_files(const std::string& folder) { return cache_entries(folder, ".unchecked"); }

// The warnings and errors of the shader module while it lives.
struct ShaderWarnings {
    std::vector<std::string> texts, errors;
    ShaderWarnings() { jage::core::set_diagnostic_listener(&ShaderWarnings::on, this, nullptr); }
    ~ShaderWarnings() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    ShaderWarnings(const ShaderWarnings&) = delete;
    ShaderWarnings& operator=(const ShaderWarnings&) = delete;
    static void on(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.subsystem != "shaders") return;
        if (d.severity == jage::core::Severity::Warning) static_cast<ShaderWarnings*>(user)->texts.emplace_back(d.message);
        if (d.severity == jage::core::Severity::Error) static_cast<ShaderWarnings*>(user)->errors.emplace_back(d.message);
    }
};

// Three stages of one source: a surface's vertex stage, its fragment stage and one that writes depth alone.
std::vector<sh::CompileRequest> three_stages(const std::string& folder, sh::Target target) {
    const std::string source = p::join(folder, "surface.slang");
    JAGE_CHECK(p::write_text(source, R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float wave(float x) { return sin(x) * 0.5 + 0.5; }
[shader("vertex")] VSOut vsMain(float3 p : POSITION) { VSOut o; o.pos = float4(p, 1); o.uv = p.xy; return o; }
[shader("fragment")] float4 fsMain(VSOut i) : SV_Target { return float4(wave(i.uv.x), wave(i.uv.y), 0, 1); }
[shader("fragment")] float fsDepth(VSOut i) : SV_Target { return wave(i.pos.z); }
)"));
    std::vector<sh::CompileRequest> out;
    for (const char* entry : {"vsMain", "fsMain", "fsDepth"}) {
        sh::CompileRequest r;
        r.source_path = source;
        r.search_paths = {folder};
        r.entry = entry;
        r.stage = entry[0] == 'v' ? sh::Stage::Vertex : sh::Stage::Fragment;
        r.target = target;
        r.profile = "desktop";
        out.push_back(std::move(r));
    }
    return out;
}

// The fragment stages of per_pixel.slang, each with an index that is not uniform.
std::vector<sh::CompileRequest> per_pixel_stages(const char* profile) {
    std::vector<sh::CompileRequest> out;
    for (const char* entry : {"fsPerPixel", "fsPerVertex", "fsPerPixelBranch"}) {
        sh::CompileRequest r;
        r.source_path = p::join(JAGE_SHADER_TEST_DIR, "per_pixel.slang");
        r.search_paths = {JAGE_SHADER_TEST_DIR, p::join(sh::engine_library_path(), "rhi")};
        r.entry = entry;
        r.stage = sh::Stage::Fragment;
        r.target = sh::Target::Metal;
        r.profile = profile;
        out.push_back(std::move(r));
    }
    return out;
}

bool same_answer(const sh::CompileResult& a, const sh::CompileResult& b) {
    const auto binding = [](const sh::Binding& x, const sh::Binding& y) { return x.name == y.name && x.kind == y.kind && x.set == y.set && x.slot == y.slot && x.count == y.count && x.size == y.size && x.writable == y.writable; };
    return a.ok == b.ok && a.key == b.key && a.code == b.code && a.threadgroup == b.threadgroup && a.inputs.size() == b.inputs.size() && std::ranges::equal(a.bindings, b.bindings, binding);
}
}  // namespace

// The stages of one source come from one checked session, and so do their uniformity checks; Vulkan's check reads the code itself.
JAGE_TEST(compile, the_stages_of_a_source_open_one_slang_session) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-one-session");
    for (const sh::Target target : {sh::Target::Spirv, sh::Target::Metal}) {
        const std::vector<sh::CompileRequest> stages = three_stages(dir.path(), target);
        const std::string name(sh::target_name(target));
        sh::set_cache_directory(p::join(dir.path(), "alone-" + name));
        std::vector<sh::CompileResult> alone;
        for (const sh::CompileRequest& r : stages) alone.push_back(sh::compile(r));
        const std::uint64_t first = sh::slang_boundary::sessions_opened_for_test();
        sh::set_cache_directory(p::join(dir.path(), "together-" + name));
        const std::vector<sh::CompileResult> together = sh::compile_stages(stages);
        const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test() - first;
        std::printf("    %s: three stages, %llu Slang sessions\n", name.c_str(), static_cast<unsigned long long>(opened));
        JAGE_CHECK(opened == (target == sh::Target::Spirv ? 1u : 2u));
        JAGE_CHECK(together.size() == 3);
        for (std::size_t i = 0; i < together.size(); ++i) {
            if (!together[i].ok) std::printf("    %s: %s\n", stages[i].entry.c_str(), together[i].diagnostics.c_str());
            JAGE_CHECK(together[i].ok && !together[i].from_cache && same_answer(together[i], alone[i]));
        }
        const auto entries = cache_entries(p::join(dir.path(), "together-" + name));
        JAGE_CHECK(entries.size() == 3 && entries == cache_entries(p::join(dir.path(), "alone-" + name)));
    }
}

// Stages whose settings differ take a session each, whatever order they are asked in, and answer in the order asked.
JAGE_TEST(compile, stages_with_other_defines_or_precise_floats_take_a_session_of_their_own) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-session-order");
    std::vector<sh::CompileRequest> stages = three_stages(dir.path(), sh::Target::Hlsl);
    stages.push_back(stages[0]);
    stages.push_back(stages[1]);
    stages[1].defines = stages[4].defines = {"OTHER=1"};
    stages[4].entry = "fsDepth";
    stages[3].defines = {"THIRD=1"};
    const std::vector<sh::CompileRequest> asked{stages[0], stages[1], stages[2], stages[4], stages[3]};
    sh::set_cache_directory(p::join(dir.path(), "alone"));
    std::vector<sh::CompileResult> alone;
    for (const sh::CompileRequest& r : asked) alone.push_back(sh::compile(r));
    sh::set_cache_directory(p::join(dir.path(), "together"));
    std::vector<sh::CompileResult> together;
    const std::uint64_t first = sh::slang_boundary::sessions_opened_for_test();
    {
        const sh::ChecksFollow checks_follow;
        together = sh::compile_stages(asked);
    }
    // the D3D12 vertex stage is precise, its fragment stage is not; OTHER's two fragment stages share one
    const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test() - first;
    std::printf("    five stages of four settings: %llu Slang sessions\n", static_cast<unsigned long long>(opened));
    JAGE_CHECK(opened == 4);
    while (sh::run_later_checks()) {}
    JAGE_CHECK(together.size() == asked.size());
    for (std::size_t i = 0; i < together.size(); ++i) JAGE_CHECK(together[i].ok && same_answer(together[i], alone[i]));
    JAGE_CHECK(cache_entries(p::join(dir.path(), "together")) == cache_entries(p::join(dir.path(), "alone")));
}

// Under ChecksFollow a stage is there before its uniformity check: its entry is stored with the check, equal to one checked first.
JAGE_TEST(compile, a_stage_is_there_before_its_check_and_stored_with_it) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-later-check");
    const std::string checked_first = p::join(dir.path(), "checked-first"), follows = p::join(dir.path(), "follows");
    const std::vector<sh::CompileRequest> stages = per_pixel_stages("desktop");
    std::vector<sh::CompileResult> before;
    std::vector<std::string> warned;
    {
        const ShaderWarnings warnings;
        sh::set_cache_directory(checked_first);
        for (const sh::CompileRequest& r : stages) before.push_back(sh::compile(r));
        warned = warnings.texts;
    }
    JAGE_CHECK(sh::later_checks() == 0 && cache_entries(checked_first).size() == 3 && warned.size() == 3);
    const ShaderWarnings warnings;
    sh::set_cache_directory(follows);
    const std::uint64_t first = sh::slang_boundary::sessions_opened_for_test();
    std::vector<sh::CompileResult> results;
    {
        const sh::ChecksFollow checks_follow;
        results = sh::compile_stages(stages);
        const sh::CompileResult again = sh::compile(stages[0]);  // asked once more while its check waits
        JAGE_CHECK(again.ok && again.from_cache && same_answer(again, results[0]));
    }
    const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test() - first;
    std::printf("    %zu results from %llu session, %zu entries, %zu checks wait\n", results.size(), static_cast<unsigned long long>(opened), cache_entries(follows).size(), sh::later_checks());
    JAGE_CHECK(opened == 1 && results.size() == 3 && cache_entries(follows).empty() && sh::later_checks() == 3 && sh::later_check_waits() && warnings.texts.empty());
    for (std::size_t i = 0; i < results.size(); ++i) JAGE_CHECK(results[i].ok && results[i].non_uniform.empty() && same_answer(results[i], before[i]));
    JAGE_CHECK(sh::run_later_checks());
    JAGE_CHECK(!sh::run_later_checks() && sh::later_checks() == 0 && !sh::later_check_waits());
    JAGE_CHECK(cache_entries(follows) == cache_entries(checked_first));
    for (const std::string& w : warnings.texts) std::printf("    %s", w.c_str());
    JAGE_CHECK(warnings.texts == warned && warned[0].find(" at ") != std::string::npos && warned[0].find("per_pixel.slang:") != std::string::npos);
    // the next ask answers with what the check found
    const sh::CompileResult warm = sh::compile(stages[0]);
    JAGE_CHECK(warm.ok && warm.from_cache && warm.non_uniform.size() == before[0].non_uniform.size() && !warm.non_uniform.empty());
}

// Where the check decides about the result it comes first: a profile that refuses the access, a compute stage, Vulkan's own code.
JAGE_TEST(compile, a_check_that_decides_about_the_result_comes_before_it) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-check-first");
    sh::set_cache_directory(dir.path());
    const sh::ChecksFollow checks_follow;
    for (const sh::CompileResult& r : sh::compile_stages(per_pixel_stages("low")))
        JAGE_CHECK(!r.ok && r.diagnostics.find("error: non-uniform resource index") != std::string::npos);
    std::vector<sh::CompileRequest> others = per_pixel_stages("desktop");
    others.resize(2);
    others[0].entry = "csPerThread";
    others[0].stage = sh::Stage::Compute;
    others[1].target = sh::Target::Spirv;
    for (const sh::CompileResult& r : sh::compile_stages(others)) JAGE_CHECK(r.ok && !r.non_uniform.empty());
    JAGE_CHECK(sh::later_checks() == 0 && cache_entries(dir.path()).size() == 2);
    // whoever asks without the scope, or in a batch, gets a checked result
    const std::vector<sh::CompileRequest> stages = per_pixel_stages("desktop");
    JAGE_CHECK(sh::compile_stages(stages).size() == 3 && sh::later_checks() == 3);
    const ShaderWarnings warnings;
    const std::vector<sh::CompileResult> batch = sh::compile_batch({&stages[1], 1});
    JAGE_CHECK(batch.size() == 1 && batch[0].ok && !batch[0].non_uniform.empty() && sh::later_checks() == 2 && warnings.texts.size() == 1);
    while (sh::run_later_checks()) {}
    JAGE_CHECK(warnings.texts.size() == 3 && cache_entries(dir.path()).size() == 5);
    // the ways of a build and its census: a batch, one that only fills the cache, requests asked once, the command
    const jage::jobs::ScopedStart pool(4);
    const auto fresh = [&](const char* name) {
        const std::string folder = p::join(dir.path(), name);
        sh::set_cache_directory(folder);
        return folder;
    };
    const std::string batched = fresh("batched");
    JAGE_CHECK(sh::compile_batch(stages).size() == 3 && sh::later_checks() == 0 && cache_entries(batched).size() == 3);
    const std::string filled = fresh("filled");
    sh::precompile_batch(stages);
    JAGE_CHECK(sh::later_checks() == 0 && cache_entries(filled) == cache_entries(batched));
    const std::string once = fresh("once");
    sh::AskedOnce asked;
    JAGE_CHECK(asked.ask(stages, {}, {}) && sh::later_checks() == 0 && cache_entries(once) == cache_entries(batched));
    const std::string commanded = fresh("commanded");
    const jage::core::Command* const command = jage::core::find_command("shader-compile");
    const std::vector<std::string_view> args{stages[0].source_path, "--entry", stages[0].entry, "--stage", "fragment", "--target", "metal", "--profile", "desktop", "--include", stages[0].search_paths[1]};
    JAGE_CHECK(command != nullptr && jage::core::run_command(*command, args) == 0 && sh::later_checks() == 0 && cache_entries(commanded).size() == 1);
}

// A program that ends before the checks leaves its stages to the next game or editor, which compiles none of them again and makes the checks.
JAGE_TEST(compile, a_stage_whose_check_is_dropped_is_taken_by_the_next_start_and_checked_there) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-dropped-check");
    const std::string alone = p::join(dir.path(), "alone"), cache = p::join(dir.path(), "cache");
    const std::vector<sh::CompileRequest> stages = per_pixel_stages("desktop");
    sh::set_cache_directory(alone);
    for (const sh::CompileRequest& r : stages) JAGE_CHECK(sh::compile(r).ok);
    JAGE_CHECK(unchecked_files(alone).empty());
    sh::set_cache_directory(cache);
    const auto start = [&] {
        const sh::ChecksFollow checks_follow;
        return sh::compile_stages(stages);
    };
    const std::vector<sh::CompileResult> first = start();
    for (const sh::CompileResult& r : first) JAGE_CHECK(r.ok && !r.from_cache);
    JAGE_CHECK(unchecked_files(cache).size() == 3);
    int made = 0;
    JAGE_CHECK(sh::run_later_checks([&] { return ++made == 1; }));  // stopped after one
    JAGE_CHECK(sh::later_checks() == 2 && cache_entries(cache).size() == 1 && unchecked_files(cache).size() == 2);
    sh::drop_later_checks();
    JAGE_CHECK(sh::later_checks() == 0 && !sh::run_later_checks() && cache_entries(cache).size() == 1 && unchecked_files(cache).size() == 2);
    const ShaderWarnings warnings;
    const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test();
    const std::vector<sh::CompileResult> second = start();
    for (std::size_t i = 0; i < second.size(); ++i) JAGE_CHECK(second[i].ok && second[i].from_cache && same_answer(second[i], first[i]));
    JAGE_CHECK(sh::slang_boundary::sessions_opened_for_test() == opened && sh::later_checks() == 2);
    while (sh::run_later_checks()) {}
    JAGE_CHECK(cache_entries(cache) == cache_entries(alone) && unchecked_files(cache).empty() && warnings.texts.size() == 3);
}

JAGE_TEST(compile, a_replay_reads_an_unchecked_stage_only_where_its_check_can_follow) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-unchecked-replay");
    const sh::CompileRequest stage = three_stages(dir.path(), sh::Target::Metal)[1];
    sh::set_cache_directory(p::join(dir.path(), "entries"));
    sh::CompileResult saved, hit;
    {
        const sh::ChecksFollow checks;
        saved = sh::compile(stage);
        sh::drop_later_checks();
    }
    JAGE_CHECK(saved.ok && !sh::read_entry(saved.key, hit));
    {
        const sh::ChecksFollow checks;
        JAGE_CHECK(!sh::read_entry(saved.key, hit, "low"));
        JAGE_CHECK(sh::read_entry(saved.key, hit) && hit.key == saved.key && hit.from_cache && hit.code == saved.code);
        JAGE_CHECK(sh::later_checks() == 0 && cache_entries(sh::cache_directory()).empty());
        const sh::CompileResult requested = sh::compile(stage);
        JAGE_CHECK(requested.ok && requested.from_cache && sh::later_checks() == 1);
    }
    while (sh::run_later_checks()) {}
    JAGE_CHECK(sh::read_entry(saved.key, hit) && unchecked_files(sh::cache_directory()).empty());
}

// Whatever stands in an unchecked file, a build compiles the stage; a game takes only a whole one of the stage's own key.
JAGE_TEST(compile, an_unchecked_file_never_reaches_a_build_and_a_damaged_one_is_none) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-unchecked-file");
    const std::vector<sh::CompileRequest> stages = three_stages(dir.path(), sh::Target::Metal);
    const std::string alone = p::join(dir.path(), "alone"), left = p::join(dir.path(), "left");
    sh::set_cache_directory(alone);
    std::vector<sh::CompileResult> right;
    for (const sh::CompileRequest& r : stages) right.push_back(sh::compile(r));
    const auto entries = cache_entries(alone);
    const std::string key = sh::key_hex(right[1].key), other = sh::key_hex(right[2].key);
    const auto ask_in_play = [&] {
        const sh::ChecksFollow checks_follow;
        const sh::CompileResult r = sh::compile(stages[1]);
        sh::drop_later_checks();
        return r;
    };
    sh::set_cache_directory(left);
    JAGE_CHECK(ask_in_play().ok);
    const auto whole = unchecked_files(left);
    JAGE_CHECK(whole.size() == 1 && whole.contains(key + ".unchecked"));
    if (!whole.contains(key + ".unchecked")) return;
    const std::vector<std::uint8_t>& good = whole.at(key + ".unchecked");
    // the depth stage's code under the fragment stage's key, sealed as the engine seals: a game takes it, so a build that did would ship it
    std::vector<std::uint8_t> sealed(key.begin(), key.end());
    const std::vector<std::uint8_t>& depth = entries.at(other + ".bin");
    sealed.insert(sealed.end(), depth.begin(), depth.end());
    const jage::core::Sha256 seal = jage::core::sha256(sealed);
    std::vector<std::uint8_t> wrong(good.begin(), good.begin() + 4);
    wrong.insert(wrong.end(), seal.bytes.begin(), seal.bytes.end());
    wrong.insert(wrong.end(), depth.begin(), depth.end());
    int folders = 0;
    const auto plant = [&](const std::vector<std::uint8_t>& bytes) {
        const std::string folder = p::join(dir.path(), "planted-" + std::to_string(folders++));
        JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, key + ".unchecked"), bytes));
        sh::set_cache_directory(folder);
        return folder;
    };
    plant(wrong);
    const sh::CompileResult taken = ask_in_play();
    JAGE_CHECK(taken.ok && taken.from_cache && taken.code == right[2].code && taken.code != right[1].code);

    const jage::jobs::ScopedStart pool(4);
    const std::span<const sh::CompileRequest> one{&stages[1], 1};
    const jage::core::Command* const compile = jage::core::find_command("shader-compile");
    const jage::core::Command* const set = jage::core::find_command("shader-set");
    const std::vector<std::string_view> args{stages[1].source_path, "--entry", stages[1].entry, "--stage", "fragment", "--target", "metal", "--profile", "desktop", "--include", stages[1].search_paths[0]};
    JAGE_CHECK(compile != nullptr && set != nullptr);
    if (compile == nullptr || set == nullptr) return;
    const std::vector<std::pair<const char*, std::function<bool()>>> ways{
        {"compile", [&] { return sh::compile(stages[1]).ok; }},
        {"compile_stages", [&] { return sh::compile_stages(one).front().ok; }},
        {"compile_batch", [&] { return sh::compile_batch(one).front().ok; }},
        {"precompile_batch", [&] { sh::precompile_batch(std::span(stages).subspan(1)); return true; }},
        {"AskedOnce", [&] { sh::AskedOnce asked; return asked.ask(one); }},
        {"shader-compile", [&] { return jage::core::run_command(*compile, args) == 0; }},
    };
    for (const auto& [name, way] : ways) {
        const std::string folder = plant(wrong);
        const bool ok = way();
        const auto made = cache_entries(folder);
        const bool compiled = ok && made.contains(key + ".bin") && made.at(key + ".bin") == entries.at(key + ".bin") && unchecked_files(folder).empty();
        if (!compiled) std::printf("    %s took the unchecked file\n", name);
        JAGE_CHECK(compiled);
    }
    // the set an engine or a game brings holds none, and neither is one in such a set read
    const std::string mixed = plant(wrong), shipped = p::join(dir.path(), "shipped");
    JAGE_CHECK(p::write_file(p::join(mixed, other + ".bin"), depth));
    const std::vector<std::string_view> gather{"--out", shipped, "--cache", mixed};
    JAGE_CHECK(jage::core::run_command(*set, gather) == 0 && cache_entries(shipped).size() == 1 && unchecked_files(shipped).empty());
    const std::string pack = plant(wrong);
    sh::set_cache_directory(p::join(dir.path(), "beside-a-pack"));
    const std::string no_pack = sh::precompiled_directory();
    sh::set_precompiled_directory(pack);
    const sh::CompileResult beside = ask_in_play();
    sh::set_precompiled_directory(no_pack);
    JAGE_CHECK(beside.ok && !beside.from_cache && same_answer(beside, right[1]));

    std::vector<std::uint8_t> older = good, flipped = good;
    older[0] ^= 1u;
    flipped[good.size() / 2] ^= 1u;
    const std::vector<std::uint8_t> cut(good.begin(), good.end() - 1), head(good.begin(), good.begin() + 20);
    sh::set_cache_directory(p::join(dir.path(), "another-key"));
    {
        const sh::ChecksFollow checks_follow;
        JAGE_CHECK(sh::compile(stages[2]).ok);
        sh::drop_later_checks();
    }
    const auto foreign = unchecked_files(p::join(dir.path(), "another-key"));
    JAGE_CHECK(foreign.size() == 1);
    if (foreign.empty()) return;
    const std::pair<const char*, std::vector<std::uint8_t>> damaged[] = {
        {"cut", cut}, {"a piece of the head", head}, {"empty", {}}, {"another form", older}, {"a changed byte", flipped}, {"another key's", foreign.begin()->second}};
    for (const auto& [name, bytes] : damaged) {
        const std::string folder = plant(bytes);
        {
            const sh::ChecksFollow checks;
            sh::CompileResult replayed;
            JAGE_CHECK(!sh::read_entry(right[1].key, replayed));
        }
        const sh::CompileResult r = ask_in_play();
        const bool anew = r.ok && !r.from_cache && same_answer(r, right[1]) && unchecked_files(folder) == whole;
        if (!anew) std::printf("    a file that is %s was taken\n", name);
        JAGE_CHECK(anew);
    }
    // the cache's bound counts it and takes it away with its entries
    const std::string bounded = plant(good);
    JAGE_CHECK(p::write_file(p::join(bounded, other + ".bin"), depth));
    const sh::CacheStats full = sh::cache_stats(bounded), empty = sh::trim_cache(0, bounded);
    JAGE_CHECK(full.entries == 2 && full.bytes == good.size() + depth.size() && empty.ok && empty.removed_entries == 2 && cache_entries(bounded).empty() && unchecked_files(bounded).empty());
}

// One stage's failure stays its own: the stages behind it compile, from a new session where the open one is lost.
JAGE_TEST(compile, a_stage_that_fails_does_not_fail_the_others_of_its_source) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-one-fails");
    const std::string source = p::join(dir.path(), "fails.slang");
    JAGE_CHECK(p::write_text(source, R"(
interface IShade { static float value(); }
struct Red : IShade { static float value() { return 1; } }
[shader("vertex")] float4 vsMain(float3 p : POSITION) : SV_Position { return float4(p, 1); }
[shader("fragment")] float4 fsShade<S : IShade>() : SV_Target { return S.value(); }
[shader("fragment")] float4 fsLast() : SV_Target { return 0.25; }
)"));
    std::vector<sh::CompileRequest> stages;
    for (const char* entry : {"vsMain", "fsShade<Blue>", "fsShade<Red>", "fsNone", "fsLast"}) {
        sh::CompileRequest r;
        r.source_path = source;
        r.search_paths = {dir.path()};
        r.entry = entry;
        r.stage = entry[0] == 'v' ? sh::Stage::Vertex : sh::Stage::Fragment;
        r.target = sh::Target::Metal;
        stages.push_back(std::move(r));
    }
    sh::set_cache_directory(p::join(dir.path(), "alone"));
    std::vector<sh::CompileResult> alone;
    for (const sh::CompileRequest& r : stages) alone.push_back(sh::compile(r));
    sh::set_cache_directory(p::join(dir.path(), "together"));
    const std::vector<sh::CompileResult> together = sh::compile_stages(stages);
    for (std::size_t i = 0; i < stages.size(); ++i) {
        const bool fails = i == 1 || i == 3;
        if (together[i].ok == fails) std::printf("    %s: %s\n", stages[i].entry.c_str(), together[i].diagnostics.c_str());
        JAGE_CHECK(together[i].ok != fails && same_answer(together[i], alone[i]) && together[i].diagnostics == alone[i].diagnostics);
    }
    JAGE_CHECK(cache_entries(p::join(dir.path(), "together")) == cache_entries(p::join(dir.path(), "alone")));
    // an exception inside the compiler takes its sessions along, and the next stage opens new ones
    sh::set_cache_directory(p::join(dir.path(), "throws"));
    sh::slang_boundary::throw_on_next_compile_for_test("simulated internal error");
    const std::vector<sh::CompileResult> thrown = sh::compile_stages(stages);
    JAGE_CHECK(!thrown[0].ok && thrown[0].diagnostics.find("simulated internal error") != std::string::npos);
    JAGE_CHECK(thrown[2].ok && thrown[4].ok && same_answer(thrown[2], alone[2]) && same_answer(thrown[4], alone[4]));
    // one in a check that follows is said, and nothing of its stage is kept
    sh::set_cache_directory(p::join(dir.path(), "check-throws"));
    {
        const sh::ChecksFollow checks_follow;
        JAGE_CHECK(sh::compile(stages[0]).ok && sh::later_checks() == 1);
    }
    sh::slang_boundary::throw_on_next_compile_for_test("simulated internal error");
    JAGE_CHECK(sh::run_later_checks() && sh::later_checks() == 0 && cache_entries(p::join(dir.path(), "check-throws")).empty());
    const sh::CompileResult again = sh::compile(stages[0]);
    JAGE_CHECK(again.ok && !again.from_cache && cache_entries(p::join(dir.path(), "check-throws")).size() == 1);
}

// A source whose SPIR-V form does not load draws on in this run: one error names it, nothing of it stays in the cache, and it compiles again.
JAGE_TEST(compile, a_check_that_fails_behind_its_result_is_told_once_and_stores_nothing) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-check-fails");
    std::vector<sh::CompileRequest> stages;
    JAGE_CHECK(p::write_text(p::join(dir.path(), "part.slang"), "#if JAGE_BINDLESS_NATIVE_HANDLES\nstatic const float kPart = 0.5;\n#else\nstatic const float kPart = not_there;\n#endif\n"));
    for (const std::string name : {"one", "two"}) {  // of two texts: one text in two files has one key and is one stage
        const std::string source = p::join(dir.path(), name + ".slang");
        JAGE_CHECK(p::write_text(source, "#include \"part.slang\"\nstatic const float " + name + " = kPart;\n[shader(\"vertex\")] float4 vsMain(float3 p : POSITION) : SV_Position { return float4(p, " + name + "); }\n"
                                         "[shader(\"fragment\")] float4 fsMain() : SV_Target { return " + name + "; }\n"));
        for (const char* entry : {"vsMain", "fsMain"}) {
            sh::CompileRequest r;
            r.source_path = source;
            r.search_paths = {dir.path()};
            r.entry = entry;
            r.stage = entry[0] == 'v' ? sh::Stage::Vertex : sh::Stage::Fragment;
            r.target = sh::Target::Metal;
            r.profile = "desktop";
            stages.push_back(std::move(r));
        }
    }
    const std::string cache = p::join(dir.path(), "cache");
    sh::set_cache_directory(cache);
    for (int round = 1; round <= 2; ++round) {
        const ShaderWarnings said;
        {
            const sh::ChecksFollow checks_follow;
            for (const sh::CompileResult& r : sh::compile_stages(stages)) JAGE_CHECK(r.ok && !r.from_cache);
        }
        JAGE_CHECK(sh::later_checks() == 4 && said.errors.empty());
        while (sh::run_later_checks()) {}
        for (const std::string& e : said.errors) std::printf("    %s\n", e.c_str());
        JAGE_CHECK(said.errors.size() == 1 && said.errors[0].find("part.slang") != std::string::npos && said.errors[0].find("not_there") != std::string::npos);
        JAGE_CHECK(cache_entries(cache).empty() && unchecked_files(cache).empty());
    }
    for (const sh::CompileResult& r : sh::compile_stages(stages)) JAGE_CHECK(!r.ok && r.diagnostics.find("part.slang") != std::string::npos);  // checked first, as a build does
}

// Bug: `compile` answered with a stage another asker had got before its check, also where the check fails; only what draws a frame asks for that.
JAGE_TEST(compile, a_stage_handed_out_before_its_check_is_checked_for_whoever_asks_without_a_scope) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-asked-again");
    sh::CompileRequest fails;
    fails.source_path = p::join(dir.path(), "fails.slang");
    fails.search_paths = {dir.path()};
    fails.entry = "fsMain";
    fails.stage = sh::Stage::Fragment;
    fails.target = sh::Target::Metal;
    fails.profile = "desktop";
    JAGE_CHECK(p::write_text(fails.source_path, "#if JAGE_BINDLESS_NATIVE_HANDLES\nstatic const float kPart = 0.5;\n#else\nstatic const float kPart = not_there;\n#endif\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return kPart; }\n"));
    const sh::CompileRequest finds = per_pixel_stages("desktop")[0];
    using Ask = std::function<sh::CompileResult(const sh::CompileRequest&)>;
    const Ask one = [](const sh::CompileRequest& q) { return sh::compile(q); }, group = [](const sh::CompileRequest& q) { return sh::compile_stages({&q, 1}).front(); };
    int folder = 0;
    for (const Ask& ask : {one, group}) {
        for (const sh::CompileRequest* const q : std::initializer_list<const sh::CompileRequest*>{&fails, &finds}) {
            const std::string cache = p::join(dir.path(), "cache-" + std::to_string(folder++));
            sh::set_cache_directory(cache);
            const ShaderWarnings said;
            {
                const sh::ChecksFollow checks_follow;
                const sh::CompileResult first = ask(*q);
                JAGE_CHECK(first.ok && !first.from_cache && sh::later_checks() == 1);
            }
            const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test();
            {
                const sh::UncheckedAnswers for_a_frame;
                const sh::CompileResult drawn = ask(*q);
                JAGE_CHECK(drawn.ok && drawn.from_cache && drawn.non_uniform.empty());
            }
            JAGE_CHECK(sh::later_checks() == 1 && sh::slang_boundary::sessions_opened_for_test() == opened && said.texts.empty() && cache_entries(cache).empty());
            const sh::CompileResult checked = ask(*q);
            if (q == &fails) JAGE_CHECK(!checked.ok && checked.diagnostics.find("not_there") != std::string::npos && cache_entries(cache).empty());
            else JAGE_CHECK(checked.ok && !checked.non_uniform.empty() && said.texts.size() == 1 && cache_entries(cache).size() == 1);
            JAGE_CHECK(sh::later_checks() == 0 && unchecked_files(cache).empty());
        }
    }
    // a batch that answers nobody runs in a start's frames too, so it leaves a waiting check to whoever makes it
    const jage::jobs::ScopedStart pool(4);
    sh::set_cache_directory(p::join(dir.path(), "batch"));
    const std::vector<sh::CompileRequest> both{fails, finds};
    {
        const sh::ChecksFollow checks_follow;
        for (const sh::CompileResult& r : sh::compile_stages(both)) JAGE_CHECK(r.ok);
    }
    const std::uint64_t opened = sh::slang_boundary::sessions_opened_for_test();
    sh::precompile_batch(both);
    JAGE_CHECK(sh::later_checks() == 2 && sh::slang_boundary::sessions_opened_for_test() == opened);
    sh::drop_later_checks();
}

// Bug: the shutdown dropped the waiting checks once, and the one a compile under way left behind it held the shutdown for ever.
JAGE_TEST(compile, a_shutdown_ends_behind_a_compile_that_leaves_its_check) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-shutdown-check");
    sh::set_cache_directory(dir.path());
    const sh::CompileRequest stage = per_pixel_stages("desktop")[0];
    std::atomic<bool> compiles{false}, goes_on{false}, ended{false};
    const auto wait_for = [](const std::atomic<bool>& what, double seconds) {
        for (const jage::test::HangDeadline deadline(seconds); deadline.open() && !what;) p::sleep_ns(1'000'000);
        return what.load();
    };
    sh::slang_boundary::run_before_next_compile_for_test([&] {
        compiles = true;
        (void)wait_for(goes_on, 60.0);
    });
    sh::CompileResult made;
    std::thread asks([&] {
        const sh::ChecksFollow checks_follow;
        made = sh::compile(stage);
    });
    const bool under_way = wait_for(compiles, 60.0);
    std::thread ends([&] {
        sh::shutdown();
        ended = true;
    });
    p::sleep_ns(200'000'000);  // the shutdown has dropped what waited and is at its wait
    const bool waits = !ended;
    goes_on = true;
    asks.join();
    const bool in_time = wait_for(ended, 20.0);
    if (!in_time) sh::drop_later_checks();  // lets one that hangs go, so the test ends
    ends.join();
    JAGE_CHECK(under_way && waits && made.ok && !made.from_cache);
    JAGE_CHECK(in_time && sh::later_checks() == 0 && cache_entries(dir.path()).empty() && unchecked_files(dir.path()).size() == 1);
}

// Each stage names the files its own compile read that the key did not hash, also behind stages that read none.
JAGE_TEST(compile, a_file_the_key_missed_fails_every_stage_of_the_group_that_reads_it) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-group-unhashed");
    const std::string source = p::join(dir.path(), "main.slang");
    JAGE_CHECK(p::write_text(p::join(dir.path(), "pick.slang"), "public static const float kPick = 0.5;\n"));
    JAGE_CHECK(p::write_text(source, R"(
#if PICKED
#define MOD pick
import MOD;
#else
static const float kPick = 0.25;
#endif
[shader("vertex")] float4 vsMain(float3 p : POSITION) : SV_Position { return float4(p, 1); }
[shader("fragment")] float4 fsMain() : SV_Target { return kPick; }
)"));
    std::vector<sh::CompileRequest> stages;
    for (const bool picked : {false, true}) {
        for (const char* entry : {"vsMain", "fsMain"}) {
            sh::CompileRequest r;
            r.source_path = source;
            r.search_paths = {dir.path()};
            r.entry = entry;
            r.stage = entry[0] == 'v' ? sh::Stage::Vertex : sh::Stage::Fragment;
            r.target = sh::Target::Spirv;
            if (picked) r.defines = {"PICKED=1"};
            stages.push_back(std::move(r));
        }
    }
    sh::set_cache_directory(p::join(dir.path(), "cache"));
    for (int round = 0; round < 2; ++round) {
        const std::vector<sh::CompileResult> r = sh::compile_stages(stages);
        JAGE_CHECK(r[0].ok && r[1].ok && !r[2].ok && !r[3].ok);
        JAGE_CHECK(r[2].diagnostics.find("pick.slang") != std::string::npos && r[3].diagnostics.find("pick.slang") != std::string::npos);
        JAGE_CHECK(cache_entries(p::join(dir.path(), "cache")).size() == 2);
    }
}

// Lanes that hand out first, a batch that needs the checks and the thread that makes them, side by side.
JAGE_TEST(compile, later_checks_run_beside_threads_that_compile_and_a_batch_that_needs_them) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-checks-beside");
    sh::set_cache_directory(p::join(dir.path(), "alone"));
    const std::vector<sh::CompileRequest> plain = three_stages(dir.path(), sh::Target::Metal), warned = per_pixel_stages("desktop");
    std::vector<sh::CompileRequest> all = plain;
    all.insert(all.end(), warned.begin(), warned.end());
    std::vector<sh::CompileResult> alone;
    for (const sh::CompileRequest& r : all) alone.push_back(sh::compile(r));
    sh::set_cache_directory(p::join(dir.path(), "beside"));
    const jage::jobs::ScopedStart pool;
    std::vector<sh::CompileResult> first, second, batch;
    std::atomic<int> lanes{2};
    const auto lane = [&](const std::vector<sh::CompileRequest>& stages, std::vector<sh::CompileResult>& out) {
        const sh::ChecksFollow checks_follow;
        out = sh::compile_stages(stages);
        lanes.fetch_sub(1, std::memory_order_release);
    };
    std::thread a([&] { lane(plain, first); });
    std::thread b([&] { lane(warned, second); });
    std::thread checks([&] {
        while (lanes.load(std::memory_order_acquire) != 0 || sh::later_check_waits())
            if (!sh::run_later_checks()) p::sleep_ns(100'000);
    });
    batch = sh::compile_batch(all);
    a.join();
    b.join();
    checks.join();
    while (sh::run_later_checks()) {}
    first.insert(first.end(), second.begin(), second.end());
    JAGE_CHECK(first.size() == all.size() && batch.size() == all.size() && sh::later_checks() == 0);
    for (std::size_t i = 0; i < all.size(); ++i) {
        JAGE_CHECK(first[i].ok && same_answer(first[i], alone[i]));
        JAGE_CHECK(batch[i].ok && same_answer(batch[i], alone[i]) && batch[i].non_uniform.size() == alone[i].non_uniform.size());
    }
    JAGE_CHECK(cache_entries(p::join(dir.path(), "beside")) == cache_entries(p::join(dir.path(), "alone")));
}

// A start's batch hands its programs out before their checks when its owner makes them after it.
JAGE_TEST(compile, a_background_batch_may_leave_its_checks_for_after_it) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-batch-later");
    sh::set_cache_directory(p::join(dir.path(), "cache"));
    const jage::jobs::ScopedStart pool;
    const std::vector<sh::CompileRequest> stages = three_stages(dir.path(), sh::Target::Metal);
    std::atomic<int> made{0};
    {
        sh::BackgroundBatch batch(stages, "Prepare test shaders", [&](const sh::CompileRequest&) { made.fetch_add(1, std::memory_order_relaxed); }, true);
        batch.wait();
        JAGE_CHECK(batch.done() && batch.compiled() == 3 && made.load(std::memory_order_relaxed) == 3);
    }
    JAGE_CHECK(sh::later_checks() == 3 && cache_entries(p::join(dir.path(), "cache")).empty());
    while (sh::run_later_checks()) {}
    JAGE_CHECK(cache_entries(p::join(dir.path(), "cache")).size() == 3);
}

// Acceptance: every library entry compiled in groups is, byte for byte, the entry of its compile alone, for the target this machine draws with.
JAGE_TEST(compile, every_library_entry_of_a_group_equals_its_compile_alone) {
    const ScopedCacheDir restore_cache;
    const jage::test::TempDir dir("shader-library-groups");
    sh::Target target = sh::Target::Spirv;
#if defined(__APPLE__)
    target = sh::Target::Metal;
#elif defined(_WIN32)
    if (std::string why; sh::target_compiles(sh::Target::Dxil, why)) target = sh::Target::Dxil;
#endif
    std::vector<sh::CompileRequest> requests = sh::library_requests(target, "desktop");
    if (jage::test::sanitized()) {  // whole files, for a group needs more than one entry: one file of twelve
        std::map<std::string, std::size_t> files;
        for (const sh::CompileRequest& r : requests) files.try_emplace(r.source_path, files.size());
        std::erase_if(requests, [&](const sh::CompileRequest& r) { return files[r.source_path] % 12 != 0; });
    }
    const jage::jobs::ScopedStart pool;
    const std::string alone = p::join(dir.path(), "alone"), together = p::join(dir.path(), "together");
    sh::set_cache_directory(alone);
    const std::uint64_t first = sh::slang_boundary::sessions_opened_for_test();
    {
        const sh::BatchScope sessions;
        std::atomic<std::size_t> next{0}, failed{0};
        jage::jobs::Counter done;
        const auto each_alone = [&] {
            for (std::size_t i = next.fetch_add(1); i < requests.size(); i = next.fetch_add(1))
                if (!sh::compile(requests[i]).ok) failed.fetch_add(1);
        };
        for (unsigned w = 0; w < std::clamp(jage::jobs::worker_count(), 1u, 4u); ++w) jage::jobs::run(jage::jobs::JobDesc{"shader-alone", "shaders", each_alone, &done});
        jage::jobs::wait(done);
        JAGE_CHECK(failed.load() == 0);
    }
    const std::uint64_t sessions_alone = sh::slang_boundary::sessions_opened_for_test() - first;
    sh::set_cache_directory(together);
    const std::vector<sh::CompileResult> grouped = sh::compile_batch(requests);
    const std::uint64_t sessions_grouped = sh::slang_boundary::sessions_opened_for_test() - first - sessions_alone;
    for (std::size_t i = 0; i < grouped.size(); ++i) {
        const sh::CompileResult& r = grouped[i];
        if (!r.ok) std::printf("    %s %s %s:\n%s\n", std::string(sh::target_name(target)).c_str(), requests[i].source_path.c_str(), requests[i].entry.c_str(), r.diagnostics.c_str());
        JAGE_CHECK(r.ok && !r.from_cache);
    }
    const auto a = cache_entries(alone), b = cache_entries(together);
    std::size_t differ = 0;
    for (const auto& [name, bytes] : a) if (const auto it = b.find(name); it == b.end() || it->second != bytes) { ++differ; std::printf("    %s differs\n", name.c_str()); }
    std::printf("    %s: %zu entries, %zu differ; %llu sessions alone, %llu in groups\n", std::string(sh::target_name(target)).c_str(), a.size(), differ,
                static_cast<unsigned long long>(sessions_alone), static_cast<unsigned long long>(sessions_grouped));
    JAGE_CHECK(differ == 0 && a.size() == b.size() && a.size() == requests.size() && sessions_grouped < sessions_alone);
}

// A thread that compiled ends while another one makes a Slang session.
JAGE_TEST(compile, a_thread_that_compiled_ends_while_session_creation_is_held) {
    const jage::test::TempDir dir("shaders-thread-end");
    const std::string source = p::join(dir.path(), "end.slang");
    JAGE_CHECK(p::write_text(source, "[shader(\"fragment\")] float4 fsMain(float4 pos : SV_Position) : SV_Target { return float4(0, 1, 0, 1); }\n"));
    const std::string saved = sh::cache_directory();
    sh::set_cache_directory(p::join(dir.path(), "cache"));
    static std::atomic<bool> compiled, may_end, ended;
    compiled = may_end = ended = false;
    std::thread thread([&source, &dir] {
        // made before the compiler's own thread-local object, so destroyed after it
        struct Last { ~Last() { ended = true; } };
        thread_local Last last;
        (void)&last;
        sh::CompileRequest r;
        r.source_path = source; r.entry = "fsMain"; r.stage = sh::Stage::Fragment; r.target = sh::Target::Spirv;
        r.search_paths = {dir.path()};
        JAGE_CHECK(sh::compile(r).ok);
        compiled = true;
        while (!may_end) p::sleep_ns(1'000'000);
    });
    while (!compiled) p::sleep_ns(1'000'000);
    {
        const std::unique_lock held = sh::slang_boundary::hold_sessions_for_test();
        may_end = true;
        for (const jage::test::HangDeadline wait; !ended && wait.open();) p::sleep_ns(1'000'000);
        JAGE_CHECK(ended);
    }
    thread.join();
    sh::set_cache_directory(saved);
}

// Parallel compile_batch executes across distinct Slang global sessions and produces byte-identical results, cache files and request logs to serial compile.
JAGE_TEST(compile, parallel_compile_batch_is_byte_identical_to_serial_and_runs_concurrently) {
    const std::string saved_cache = sh::cache_directory();
    const jage::test::TempDir dir_tmp("shader-parallel-batch", false);
    const std::string& dir = dir_tmp.path();
    const std::string cache_serial = p::join(dir, "cache-serial");
    const std::string cache_parallel = p::join(dir, "cache-parallel");
    const std::string src_dir = p::join(dir, "src");
    const std::string broken_file = p::join(src_dir, "broken.slang");
    const std::string log_serial = p::join(dir, "log-serial.txt");
    const std::string log_parallel = p::join(dir, "log-parallel.txt");
    JAGE_CHECK(p::create_directories(cache_serial) && p::create_directories(cache_parallel) && p::create_directories(src_dir));
    JAGE_CHECK(p::write_text(broken_file, "[shader(\"fragment\")] float4 fsBroken() : SV_Target { return undefined_symbol; }\n"));

    const std::string lib = sh::engine_library_path();
    const std::string lit = p::join(p::join(lib, "renderer"), "lit.slang");
    const std::string probe = p::join(lib, "probe.slang");
    const std::string per_pixel = p::join(JAGE_SHADER_TEST_DIR, "per_pixel.slang");
    const std::vector<std::string> renderer_search{p::join(lib, "rhi"), p::join(lib, "renderer")};
    auto make_lit = [&](const char* entry, sh::Target target, const char* site) {
        sh::CompileRequest r;
        r.source_path = lit;
        r.search_paths = renderer_search;
        r.entry = entry;
        r.stage = sh::Stage::Fragment;
        r.target = target;
        r.profile = "low";
        r.site = site;
        return r;
    };
    auto make_probe = [&](const char* entry, sh::Stage stage, sh::Target target, const char* site) {
        sh::CompileRequest r;
        r.source_path = probe;
        r.entry = entry;
        r.stage = stage;
        r.target = target;
        r.site = site;
        return r;
    };
    auto make_warn = [&](const char* entry, const char* site) {
        sh::CompileRequest r;
        r.source_path = per_pixel;
        r.search_paths = {JAGE_SHADER_TEST_DIR, p::join(lib, "rhi")};
        r.entry = entry;
        r.stage = sh::Stage::Fragment;
        r.target = sh::Target::Metal;
        r.profile = "desktop";
        r.site = site;
        return r;
    };
    sh::CompileRequest broken;
    broken.source_path = broken_file;
    broken.search_paths = {src_dir};
    broken.entry = "fsBroken";
    broken.stage = sh::Stage::Fragment;
    broken.target = sh::Target::Metal;
    broken.site = "broken_site.cpp:1";

    const std::vector<sh::CompileRequest> reqs{
        make_lit("fsLit<36712576>", sh::Target::Metal, "lit_site_1.cpp:10"),
        make_lit("fsLit<36778112>", sh::Target::Metal, "lit_site_2.cpp:11"),
        make_lit("fsLit<36712592>", sh::Target::Metal, "lit_site_3.cpp:12"),
        make_lit("fsLit<36778128>", sh::Target::Metal, "lit_site_4.cpp:13"),
        make_lit("fsLit<36712576>", sh::Target::Spirv, "lit_site_5.cpp:14"),
        make_lit("fsLit<36778112>", sh::Target::Spirv, "lit_site_6.cpp:15"),
        make_lit("fsLit<36712576>", sh::Target::Metal, "lit_dup.cpp:16"),
        make_probe("vsMain", sh::Stage::Vertex, sh::Target::Spirv, "probe_1.cpp:17"),
        make_probe("vsMain", sh::Stage::Vertex, sh::Target::Metal, "probe_2.cpp:18"),
        make_probe("fsNoSuchEntry", sh::Stage::Fragment, sh::Target::Metal, "missing_a.cpp:19"),
        make_probe("fsNoSuchEntry", sh::Stage::Fragment, sh::Target::Metal, "missing_b.cpp:20"),
        broken,
        make_warn("fsPerPixel", "warn_1.cpp:21"),
        make_warn("fsPerVertex", "warn_2.cpp:22"),
        make_warn("fsPerPixel", "warn_dup.cpp:23"),
    };

    struct WarningCapture {
        std::vector<std::string> warnings;
        static void on_diag(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "shaders") {
                static_cast<WarningCapture*>(user)->warnings.emplace_back(d.message);
            }
        }
    };
    WarningCapture serial_warnings, par_warnings;

    sh::set_cache_directory(cache_serial);
    sh::set_request_log(log_serial);
    jage::core::set_diagnostic_listener(&WarningCapture::on_diag, &serial_warnings, nullptr);
    const std::uint64_t miss_serial_before = sh::missing_entry_requests();
    std::vector<sh::CompileResult> serial_results;
    serial_results.reserve(reqs.size());
    for (const sh::CompileRequest& r : reqs) serial_results.push_back(sh::compile(r));
    const std::uint64_t miss_serial_delta = sh::missing_entry_requests() - miss_serial_before;
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    sh::set_request_log("");

    const bool had_jobs = jage::jobs::started();
    const unsigned prev_workers = jage::jobs::worker_count();
    if (had_jobs) jage::jobs::stop();
    jage::jobs::start(4);

    sh::set_cache_directory(cache_parallel);
    sh::set_request_log(log_parallel);
    jage::core::set_diagnostic_listener(&WarningCapture::on_diag, &par_warnings, nullptr);
    sh::slang_boundary::reset_peak_concurrency_for_test();
    const std::uint64_t miss_par_before = sh::missing_entry_requests();
    const std::vector<sh::CompileResult> par_results = sh::compile_batch(reqs);
    const std::uint64_t miss_par_delta = sh::missing_entry_requests() - miss_par_before;
    const std::uint32_t peak = sh::slang_boundary::peak_concurrency_for_test();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    sh::set_request_log("");

    jage::jobs::stop();
    if (had_jobs) jage::jobs::start(prev_workers);
    sh::set_cache_directory(saved_cache);

    std::printf("    parallel compile_batch: %zu requests, peak concurrent Slang compiles %u\n", reqs.size(), peak);
    JAGE_CHECK(peak > 1);
    JAGE_CHECK(miss_serial_delta == 2 && miss_par_delta == 2);
    JAGE_CHECK(serial_warnings.warnings.size() == 3 && serial_warnings.warnings == par_warnings.warnings);
    JAGE_CHECK(par_results.size() == serial_results.size());
    for (std::size_t i = 0; i < reqs.size(); ++i) {
        const sh::CompileResult& a = serial_results[i];
        const sh::CompileResult& b = par_results[i];
        JAGE_CHECK(a.ok == b.ok && a.key == b.key && a.code == b.code && a.from_cache == b.from_cache && a.missing == b.missing);
        JAGE_CHECK(a.threadgroup == b.threadgroup && a.bindings.size() == b.bindings.size() && a.inputs.size() == b.inputs.size() && a.non_uniform.size() == b.non_uniform.size());
        for (std::size_t k = 0; k < a.bindings.size() && k < b.bindings.size(); ++k) {
            JAGE_CHECK(a.bindings[k].name == b.bindings[k].name && a.bindings[k].kind == b.bindings[k].kind && a.bindings[k].set == b.bindings[k].set &&
                       a.bindings[k].slot == b.bindings[k].slot && a.bindings[k].count == b.bindings[k].count && a.bindings[k].size == b.bindings[k].size && a.bindings[k].writable == b.bindings[k].writable);
        }
        if (i == 9 || i == 10) JAGE_CHECK(a.diagnostics == b.diagnostics);
    }
    JAGE_CHECK(!serial_results[0].from_cache && serial_results[6].from_cache && !par_results[0].from_cache && par_results[6].from_cache);
    JAGE_CHECK(!par_results[9].ok && par_results[9].diagnostics.find("missing_a.cpp:19") != std::string::npos);
    JAGE_CHECK(!par_results[10].ok && par_results[10].diagnostics.find("missing_b.cpp:20") != std::string::npos);
    JAGE_CHECK(!par_results[11].ok);

    // Cache directory entries and request log lines are byte-identical between serial and parallel runs.
    auto read_cache_files = [](const std::string& folder) {
        std::map<std::string, std::vector<std::uint8_t>> files;
        std::vector<p::FileInfo> list;
        if (p::list_directory(folder, list)) {
            for (const p::FileInfo& info : list) {
                if (info.directory || p::extension(info.name) != ".bin") continue;
                std::vector<std::uint8_t> bytes;
                if (p::read_file(p::join(folder, info.name), bytes)) files.emplace(info.name, std::move(bytes));
            }
        }
        return files;
    };
    const auto serial_bins = read_cache_files(cache_serial);
    const auto parallel_bins = read_cache_files(cache_parallel);
    JAGE_CHECK(!serial_bins.empty() && serial_bins == parallel_bins);
    std::string serial_log_text, par_log_text;
    JAGE_CHECK(p::read_text(log_serial, serial_log_text) && p::read_text(log_parallel, par_log_text));
    JAGE_CHECK(!serial_log_text.empty() && serial_log_text == par_log_text);
    JAGE_CHECK(par_log_text.find("fsNoSuchEntry") == std::string::npos);
    JAGE_CHECK(p::remove_directory(dir));
}

// Concurrent compile() calls for the same uncached key deduplicate cleanly on jage::jobs workers (8 MiB stacks) and return identical bytes.
JAGE_TEST(compile, concurrent_identical_key_compiles_deduplicate_without_race) {
    const std::string saved_cache = sh::cache_directory();
    const jage::test::TempDir dir_tmp("shader-inflight-dedup", false);
    const std::string& dir = dir_tmp.path();
    const std::string cache_ref = p::join(dir, "cache-ref");
    const std::string cache_race = p::join(dir, "cache-race");
    JAGE_CHECK(p::create_directories(cache_ref) && p::create_directories(cache_race));

    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.entry = "fsLit<36712576>";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    req.profile = "low";

    sh::set_cache_directory(cache_ref);
    const sh::CompileResult reference = sh::compile(req);
    JAGE_CHECK(reference.ok && !reference.code.empty());

    const bool had_jobs = jage::jobs::started();
    const unsigned prev_workers = jage::jobs::worker_count();
    if (had_jobs) jage::jobs::stop();
    jage::jobs::start(4);

    sh::set_cache_directory(cache_race);
    constexpr int kCallers = 4;
    std::vector<sh::CompileResult> out(kCallers);
    jage::jobs::Counter done;
    for (int i = 0; i < kCallers; ++i) {
        jage::jobs::run(jage::jobs::JobDesc{"shader-dedup", "shaders", [&, i] {
            out[static_cast<std::size_t>(i)] = sh::compile(req);
        }, &done});
    }
    jage::jobs::wait(done);

    jage::jobs::stop();
    if (had_jobs) jage::jobs::start(prev_workers);
    sh::set_cache_directory(saved_cache);

    int cold_count = 0;
    for (int i = 0; i < kCallers; ++i) {
        const sh::CompileResult& r = out[static_cast<std::size_t>(i)];
        JAGE_CHECK(r.ok && r.key == reference.key && r.code == reference.code && r.bindings.size() == reference.bindings.size());
        if (!r.from_cache) ++cold_count;
    }
    JAGE_CHECK(cold_count == 1);
    JAGE_CHECK(p::remove_directory(dir));
}

// Metal fragment stages with quad derivatives and no discard read [[barycentric_coord]] so Apple GPUs shade per triangle without losing HSR.
JAGE_TEST(compile, metal_fragment_stages_with_quad_derivatives_and_no_discard_read_barycentrics) {
    const std::string saved_cache = sh::cache_directory();
    const jage::test::TempDir dir_tmp("shader-metal-quad", false);
    const std::string& dir = dir_tmp.path();
    const std::string cache = p::join(dir, "cache");
    const std::string src = p::join(dir, "quad.slang");
    JAGE_CHECK(p::create_directories(cache));
    JAGE_CHECK(p::write_text(src,
        "Texture2D gTex;\n"
        "SamplerState gSamp;\n"
        "struct VSOut { float4 pos : SV_Position; float3 wpos : TEXCOORD0; float2 uv : TEXCOORD1; };\n"
        "[shader(\"vertex\")] VSOut vsMain(float3 p : POSITION) {\n"
        "    VSOut o; o.pos = float4(p, 1); o.wpos = p; o.uv = p.xy; return o;\n"
        "}\n"
        "[shader(\"fragment\")] float4 fsDeriv(VSOut i) : SV_Target0 {\n"
        "    return float4(abs(ddx(i.wpos)) + abs(ddy(i.wpos)), 1);\n"
        "}\n"
        "[shader(\"fragment\")] float4 fsSampleImplicit(VSOut i) : SV_Target0 {\n"
        "    return gTex.Sample(gSamp, i.uv);\n"
        "}\n"
        "[shader(\"fragment\")] float4 fsSampleLevel(VSOut i) : SV_Target0 {\n"
        "    return gTex.SampleLevel(gSamp, i.uv, 0.0);\n"
        "}\n"
        "Texture2D<float4> gTex2 : register(t1);\n"
        "RWStructuredBuffer<float> gVoidOut : register(u0);\n"
        "[shader(\"fragment\")] float4 fsDiscard(VSOut i) : SV_Target0 {\n"
        "    if (i.uv.x < 0.0) discard;\n"
        "    return float4(abs(ddx(i.wpos)), 1);\n"
        "}\n"
        "[shader(\"fragment\")] float4 fsNestedSample(VSOut i) : SV_Target0 {\n"
        "    return gTex.SampleLevel(gSamp, gTex2.Sample(gSamp, i.uv).xy, 0.0);\n"
        "}\n"
        "[shader(\"fragment\")] void fsVoid(VSOut i) {\n"
        "    gVoidOut[0] = ddx(i.wpos).x;\n"
        "}\n"));
    sh::set_cache_directory(cache);
    // Default is off for players and the editor: unguarded MSL and metal-quad:off key input.
    JAGE_CHECK(!sh::metal_quad_guard());
    {
        sh::CompileRequest def_req;
        def_req.source_path = src;
        def_req.search_paths = {dir};
        def_req.entry = "fsDeriv";
        def_req.stage = sh::Stage::Fragment;
        def_req.target = sh::Target::Metal;
        const sh::CompileResult def_res = compile_file(def_req);
        JAGE_CHECK(def_res.ok);
        JAGE_CHECK(std::string(def_res.code.begin(), def_res.code.end()).find("[[barycentric_coord]]") == std::string::npos);
        sh::KeyInputs ki_def;
        std::string ki_err;
        JAGE_CHECK(sh::key_inputs(def_req, ki_def, ki_err));
        bool saw_off = false;
        for (const sh::KeyInput& i : ki_def.inputs) if (i.name == "metal-fragment" && i.value == "metal-quad:off") saw_off = true;
        JAGE_CHECK(saw_off);
    }

    const auto run = [&](const char* entry, sh::Stage stage, sh::Target target) {
        sh::CompileRequest req;
        req.source_path = src;
        req.search_paths = {dir};
        req.entry = entry;
        req.stage = stage;
        req.target = target;
        req.metal_quad_guard = sh::MetalQuadGuard::On;
        return compile_file(req);
    };
    for (const sh::Target target : {sh::Target::Metal, sh::Target::MetalViaSpirv}) {
        const sh::CompileResult deriv = run("fsDeriv", sh::Stage::Fragment, target);
        if (!deriv.ok) std::printf("    deriv: %s\n", deriv.diagnostics.c_str());
        JAGE_CHECK(deriv.ok);
        const std::string deriv_msl(deriv.code.begin(), deriv.code.end());
        JAGE_CHECK(deriv_msl.find("[[barycentric_coord]]") != std::string::npos);
        const std::size_t deriv_guard = deriv_msl.find("{\n    if (as_type<uint>(_jage_bary.x) == 0x7F800001u) return ");  // the entry's first statement
        JAGE_CHECK(deriv_guard != std::string::npos && deriv_msl.find("dfdx(") != std::string::npos);
        JAGE_CHECK(deriv_msl.find("discard_fragment") == std::string::npos);

        const sh::CompileResult imp = run("fsSampleImplicit", sh::Stage::Fragment, target);
        if (!imp.ok) std::printf("    imp: %s\n", imp.diagnostics.c_str());
        JAGE_CHECK(imp.ok);
        const std::string imp_msl(imp.code.begin(), imp.code.end());
        JAGE_CHECK(imp_msl.find("[[barycentric_coord]]") != std::string::npos);
        JAGE_CHECK(imp_msl.find("discard_fragment") == std::string::npos);

        const sh::CompileResult lvl = run("fsSampleLevel", sh::Stage::Fragment, target);
        if (!lvl.ok) std::printf("    lvl: %s\n", lvl.diagnostics.c_str());
        JAGE_CHECK(lvl.ok);
        const std::string lvl_msl(lvl.code.begin(), lvl.code.end());
        JAGE_CHECK(lvl_msl.find("[[barycentric_coord]]") == std::string::npos);

        const sh::CompileResult disc = run("fsDiscard", sh::Stage::Fragment, target);
        if (!disc.ok) std::printf("    disc: %s\n", disc.diagnostics.c_str());
        JAGE_CHECK(disc.ok);
        const std::string disc_msl(disc.code.begin(), disc.code.end());
        JAGE_CHECK(disc_msl.find("discard_fragment") != std::string::npos);
        JAGE_CHECK(disc_msl.find("[[barycentric_coord]]") == std::string::npos);

        const sh::CompileResult nested = run("fsNestedSample", sh::Stage::Fragment, target);
        if (!nested.ok) std::printf("    nested: %s\n", nested.diagnostics.c_str());
        JAGE_CHECK(nested.ok);
        const std::string nested_msl(nested.code.begin(), nested.code.end());
        JAGE_CHECK(nested_msl.find("[[barycentric_coord]]") != std::string::npos);

        const sh::CompileResult void_fs = run("fsVoid", sh::Stage::Fragment, target);
        JAGE_CHECK(!void_fs.ok);
        JAGE_CHECK(void_fs.diagnostics.find("Metal quad guard") != std::string::npos);

        const sh::CompileResult vs = run("vsMain", sh::Stage::Vertex, target);
        JAGE_CHECK(vs.ok);
        const std::string vs_msl(vs.code.begin(), vs.code.end());
        JAGE_CHECK(vs_msl.find("[[barycentric_coord]]") == std::string::npos);
    }
    const sh::CompileResult hlsl = run("fsDeriv", sh::Stage::Fragment, sh::Target::Hlsl);
    JAGE_CHECK(hlsl.ok && std::string(hlsl.code.begin(), hlsl.code.end()).find("barycentric_coord") == std::string::npos);

    // Forced no-barycentrics profile and device-reported capability off: unguarded MSL, distinct key and key_inputs, void stage accepted.
    JAGE_CHECK(!sh::profile_rules(sh::kMetalNoBarycentricsProfile).metal_barycentrics);
    const sh::ProjectRootScope fixture_root(dir);
    sh::CompileRequest guarded_req;
    guarded_req.source_path = src;
    guarded_req.search_paths = {dir};
    guarded_req.entry = "fsDeriv";
    guarded_req.stage = sh::Stage::Fragment;
    guarded_req.target = sh::Target::Metal;
    guarded_req.metal_quad_guard = sh::MetalQuadGuard::On;
    sh::CompileRequest parsed_req;
    JAGE_CHECK(sh::parse_request_line(sh::request_line(guarded_req), parsed_req) && parsed_req.metal_quad_guard == sh::MetalQuadGuard::On);
    sh::CompileRequest nobary_req = guarded_req;
    nobary_req.profile = std::string(sh::kMetalNoBarycentricsProfile);
    const sh::CompileResult guarded_res = compile_file(guarded_req);
    const sh::CompileResult nobary_res = compile_file(nobary_req);
    JAGE_CHECK(guarded_res.ok && nobary_res.ok);
    JAGE_CHECK(guarded_res.key != nobary_res.key);
    JAGE_CHECK(std::string(nobary_res.code.begin(), nobary_res.code.end()).find("[[barycentric_coord]]") == std::string::npos);
    sh::KeyInputs ki_guarded, ki_nobary;
    std::string ki_err;
    JAGE_CHECK(sh::key_inputs(guarded_req, ki_guarded, ki_err) && sh::key_inputs(nobary_req, ki_nobary, ki_err));
    const auto find_input = [](const sh::KeyInputs& ki, std::string_view name) -> std::string {
        for (const sh::KeyInput& i : ki.inputs) if (i.name == name) return i.value;
        return {};
    };
    JAGE_CHECK(find_input(ki_guarded, "metal-fragment") == "metal-quad:2");
    JAGE_CHECK(find_input(ki_nobary, "metal-fragment") == "metal-quad:off");

    sh::CompileRequest void_nobary = nobary_req;
    void_nobary.entry = "fsVoid";
    const sh::CompileResult void_nobary_res = compile_file(void_nobary);
    JAGE_CHECK(void_nobary_res.ok);

    const bool saved_bary = sh::metal_barycentrics();
    struct RestoreBary { bool v; ~RestoreBary() { sh::set_metal_barycentrics(v); } } restore_bary{saved_bary};
    sh::set_metal_barycentrics(false);
    JAGE_CHECK(!sh::profile_rules("").metal_barycentrics && !sh::profile_rules("low").metal_barycentrics);
    const sh::CompileResult dev_off_res = compile_file(guarded_req);
    JAGE_CHECK(dev_off_res.ok && dev_off_res.key == nobary_res.key);
    JAGE_CHECK(std::string(dev_off_res.code.begin(), dev_off_res.code.end()).find("[[barycentric_coord]]") == std::string::npos);

    sh::set_cache_directory(saved_cache);
    JAGE_CHECK(p::remove_directory(dir));
}

#endif

namespace {
// The arrays the DXIL reader finds in a fixture's stored DXIL, or in the stage compiled now; false when it reads none.
bool fixture_arrays(const std::string& name, std::vector<std::string>& arrays) {
    std::vector<std::uint8_t> code;
    std::string error;
    if (!p::read_file(p::join(JAGE_SHADER_DXIL_DIR, name), code)) { std::printf("    cannot read %s\n", name.c_str()); return false; }
    if (!sh::dxil_indexable_arrays(code, arrays, error)) { std::printf("    %s: %s\n", name.c_str(), error.c_str()); return false; }
    return true;
}
// Whether this program compiles for D3D12; the reason is printed where it does not (manual 07, "DXC").
bool compiles_dxil() {
    std::string why;
    if (sh::target_compiles(sh::Target::Dxil, why)) return true;
    std::printf("    skipped: %s\n", why.c_str());
    return false;
}
// A listed exception: a fragment stage that keeps `count` arrays in indexable storage, and why it may.
struct AllowedArrays { std::string file, entry; std::size_t count = 0; std::string why; bool seen = false, malformed = false; };
std::vector<AllowedArrays> allowed_arrays() {
    std::vector<AllowedArrays> out;
    std::string text;
    if (!p::read_text(p::join(JAGE_SHADER_DXIL_DIR, "allowed.txt"), text)) return out;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        AllowedArrays a;
        const std::size_t s1 = line.find(' '), s2 = line.find(' ', s1 + 1), s3 = line.find(' ', s2 + 1);
        if (s1 == std::string::npos || s2 == std::string::npos || s3 == std::string::npos) { a.file = line; a.malformed = true; out.push_back(a); continue; }
        a.file = line.substr(0, s1);
        a.entry = line.substr(s1 + 1, s2 - s1 - 1);
        a.count = static_cast<std::size_t>(std::strtoul(line.substr(s2 + 1, s3 - s2 - 1).c_str(), nullptr, 10));
        a.why = line.substr(s3 + 1);
        out.push_back(a);
    }
    return out;
}
}  // namespace

JAGE_TEST(indexable, the_dxil_reader_finds_the_arrays_a_stage_keeps_in_indexable_storage) {
    std::vector<std::string> indexed, unrolled, none;
    JAGE_CHECK(fixture_arrays("indexed.dxil", indexed) && fixture_arrays("unrolled.dxil", unrolled));
    JAGE_CHECK(!indexed.empty() && unrolled.empty());
    JAGE_CHECK(std::find(indexed.begin(), indexed.end(), "[8 x float]") != indexed.end());
    std::string error;
    const std::vector<std::uint8_t> spirv{0x03, 0x02, 0x23, 0x07, 0, 0, 1, 0};
    JAGE_CHECK(!sh::dxil_indexable_arrays(spirv, none, error) && !error.empty());
    // the fixture's bitcode cut at every word before its end is refused, never read as a whole stage
    std::vector<std::uint8_t> code;
    JAGE_CHECK(p::read_file(p::join(JAGE_SHADER_DXIL_DIR, "indexed.dxil"), code) && code.size() > 32u);
    sh::DxilMetrics idx_m, unr_m;
    std::vector<std::uint8_t> unr_code;
    JAGE_CHECK(p::read_file(p::join(JAGE_SHADER_DXIL_DIR, "unrolled.dxil"), unr_code));
    JAGE_CHECK(sh::dxil_metrics(code, idx_m, error) && idx_m.bytes == code.size() && idx_m.bitcode_bytes > 1000u && idx_m.instructions == 238u && idx_m.indexable_arrays == indexed);
    JAGE_CHECK(sh::dxil_metrics(unr_code, unr_m, error) && unr_m.bytes == unr_code.size() && unr_m.bitcode_bytes > 1000u && unr_m.instructions == 244u && unr_m.indexable_arrays.empty());
    std::size_t size_at = 0;
    std::uint32_t parts = 0, bitcode = 0;
    std::memcpy(&parts, code.data() + 28, 4);
    for (std::uint32_t k = 0; k < parts && 32u + 4u * (k + 1u) <= code.size(); ++k) {
        std::uint32_t at = 0;
        std::memcpy(&at, code.data() + 32 + 4 * k, 4);
        if (at + 32u <= code.size() && std::memcmp(code.data() + at, "DXIL", 4) == 0) size_at = at + 28u;
    }
    JAGE_CHECK(size_at != 0u);
    if (size_at != 0u) std::memcpy(&bitcode, code.data() + size_at, 4);
    std::size_t read_as_whole = 0;
    for (std::uint32_t cut = 8; cut < bitcode; cut += 4) {
        std::vector<std::uint8_t> cut_code = code;
        std::memcpy(cut_code.data() + size_at, &cut, 4);
        if (sh::dxil_indexable_arrays(cut_code, none, error) || error.empty()) {
            if (read_as_whole++ == 0) std::printf("    the bitcode cut to %u of %u bytes read as a whole stage\n", cut, bitcode);
        }
    }
    JAGE_CHECK(bitcode > 1000u && read_as_whole == 0u);
    if (!compiles_dxil()) return;
    // the fixtures stay what DXC makes of their sources
    for (const char* name : {"indexed", "unrolled"}) {
        sh::CompileRequest req;
        req.source_path = p::join(JAGE_SHADER_DXIL_DIR, std::string(name) + ".slang");
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Dxil;
        const sh::CompileResult r = compile_file(req);
        std::vector<std::string> arrays, stored;
        JAGE_CHECK(r.ok && sh::dxil_indexable_arrays(r.code, arrays, error) && fixture_arrays(std::string(name) + ".dxil", stored));
        JAGE_CHECK(arrays == stored);
    }
}

JAGE_TEST(indexable, no_fragment_stage_of_the_library_keeps_a_local_array_in_indexable_storage_unless_listed) {
    if (!compiles_dxil()) return;
    std::vector<AllowedArrays> allowed = allowed_arrays();
    JAGE_CHECK(!allowed.empty());
    for (const AllowedArrays& a : allowed) if (a.malformed) std::printf("    allowed.txt: \"%s\" is not <file> <entry> <count> <why>\n", a.file.c_str());
    JAGE_CHECK(std::none_of(allowed.begin(), allowed.end(), [](const AllowedArrays& a) { return a.malformed; }));
    std::vector<sh::CompileRequest> requests;
    for (const sh::CompileRequest& req : swept(sh::library_requests(sh::Target::Dxil))) if (req.stage == sh::Stage::Fragment) requests.push_back(req);
    JAGE_CHECK(!requests.empty());
    std::vector<sh::CompileResult> results;
    {
        const jage::jobs::ScopedStart own_jobs;
        results = sh::compile_batch(requests);
    }
    const std::string lib = p::normalize(sh::engine_library_path()) + "/";
    int unlisted = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const sh::CompileResult& r = results[i];
        std::string file = p::normalize(requests[i].source_path);
        if (file.compare(0, lib.size(), lib) == 0) file = file.substr(lib.size());
        std::vector<std::string> arrays;
        std::string error;
        if (!r.ok || !sh::dxil_indexable_arrays(r.code, arrays, error)) { std::printf("    %s %s: %s%s\n", file.c_str(), requests[i].entry.c_str(), r.diagnostics.c_str(), error.c_str()); ++unlisted; continue; }
        AllowedArrays* listed = nullptr;
        for (AllowedArrays& a : allowed) if (a.file == file && a.entry == requests[i].entry) listed = &a;
        if (listed != nullptr) listed->seen = true;
        if (arrays.size() == (listed != nullptr ? listed->count : 0u)) continue;
        std::string kinds;
        for (const std::string& t : arrays) kinds += " " + t;
        std::printf("    %s %s keeps %zu arrays in indexable storage (%zu listed):%s\n", file.c_str(), requests[i].entry.c_str(), arrays.size(), listed != nullptr ? listed->count : 0u, kinds.c_str());
        ++unlisted;
    }
    for (const AllowedArrays& a : allowed) if (!a.seen && !jage::test::sanitized()) { std::printf("    allowed.txt names %s %s, which the library does not compile\n", a.file.c_str(), a.entry.c_str()); ++unlisted; }
    if (unlisted != 0) std::printf("    manual 07, \"Indexable storage\": fix the stage, or list it with its reason in engine/shaders/tests/dxil/allowed.txt\n");
    JAGE_CHECK(unlisted == 0);
}

// Every Debug entry across every JAGE_DEBUG_GROUP stays below WARP's measured safe DXIL size and instruction count (manual 07, "DXIL debug budget").
JAGE_TEST(indexable, no_debug_entry_exceeds_the_dxil_budget) {
    if (!compiles_dxil()) return;
    // Measured via dxil_metrics on WARP: fsLit<143488> passes at 171,332 B / 20,433 LLVM 3.7 instruction records and miscompiles at 232,980 B / 28,509.
    constexpr std::size_t kMaxDebugDxilBytes = 163840u;        // 160 KiB DXIL container bytes, below proven-good 171,332 B
    constexpr std::size_t kMaxDebugDxilInstructions = 19500u;  // LLVM 3.7 instruction records, below proven-good 20,433
    std::vector<unsigned> groups;
    std::size_t debug_entries = 0;
    const std::vector<sh::CompileRequest> requests = debug_fragment_requests(sh::Target::Dxil, groups, debug_entries);
    JAGE_CHECK(jage::test::sanitized() ? debug_entries > 0u : debug_entries == 9u);
    std::vector<sh::CompileResult> results;
    {
        const jage::jobs::ScopedStart own_jobs;
        results = sh::compile_batch(requests);
    }
    std::size_t worst_bytes = 0, worst_insts = 0, over = 0;
    std::string worst_bytes_name, worst_insts_name;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const sh::CompileResult& r = results[i];
        const std::string label = std::string(p::file_name(requests[i].source_path)) + " " + requests[i].entry + " group " + std::to_string(groups[i]);
        sh::DxilMetrics m;
        std::string error;
        if (!r.ok || !sh::dxil_metrics(r.code, m, error)) {
            std::printf("    %s failed: %s%s\n", label.c_str(), r.diagnostics.c_str(), error.c_str());
            ++over;
            continue;
        }
        if (m.bytes > worst_bytes) { worst_bytes = m.bytes; worst_bytes_name = label; }
        if (m.instructions > worst_insts) { worst_insts = m.instructions; worst_insts_name = label; }
        if (m.bytes > kMaxDebugDxilBytes || m.instructions > kMaxDebugDxilInstructions || !m.indexable_arrays.empty()) {
            std::printf("    %s: %zu bytes (max %zu), %zu instructions (max %zu), %zu indexable arrays\n",
                        label.c_str(), m.bytes, kMaxDebugDxilBytes, m.instructions, kMaxDebugDxilInstructions, m.indexable_arrays.size());
            ++over;
        }
    }
    std::printf("    %zu debug stages (%zu entries x %u groups): worst %zu B (limit %zu), %zu LLVM instructions (limit %zu) [%s]\n",
                requests.size(), debug_entries, kDebugViewGroupCount, worst_bytes, kMaxDebugDxilBytes, worst_insts, kMaxDebugDxilInstructions, worst_bytes_name.c_str());
    JAGE_CHECK(over == 0u);
}

namespace {
// The instructions of a SPIR-V module: its words behind the five of the head, each instruction's length in its first word's upper half
std::uint64_t spirv_instructions(std::span<const std::uint8_t> code) {
    std::uint64_t n = 0;
    for (std::size_t at = 20; at + 4 <= code.size();) {
        const std::uint32_t length = static_cast<std::uint32_t>(code[at + 2]) | static_cast<std::uint32_t>(code[at + 3]) << 8;
        if (length == 0) break;
        ++n;
        at += std::size_t{length} * 4;
    }
    return n;
}
}  // namespace

// The low profile's Lit fragments as the low tier draws them stay within their size budget (manual 07, "Low-profile Lit budget").
JAGE_TEST(compile, the_low_profile_lit_fragments_stay_within_their_size_budget) {
    const jage::test::TempDir cache_tmp("shaders-low-lit-budget", false);
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const std::string lib = sh::engine_library_path();
    struct Budget { std::uint32_t variant; const char* form; std::uint64_t spirv_instructions, metal_bytes, hlsl_bytes; };
    constexpr Budget kBudgets[] = {
        {36974720u, "Lit", 9896, 161695, 135011},
        {36976769u, "Lit, normal and mask maps", 10155, 163139, 136013},
        {36976801u, "Lit, maps and alpha clip", 10266, 165095, 137730},
        {36976785u, "Lit, maps and emission", 10223, 163387, 136197},
        {36974848u, "Simple Lit", 8259, 161472, 134787},
        {36701184u, "Unlit", 2336, 39748, 34439},
        {37007488u, "skin Lit", 12292, 179983, 151451},
        {36976769u | 1u << 28, "Lit, maps and the shore surf", 12347, 199010, 167859},
        {36976769u | 1u << 30, "Lit, maps and gi.bounce", 10584, 169552, 141776},
    };
    constexpr sh::Target kTargets[] = {sh::Target::Spirv, sh::Target::Metal, sh::Target::Hlsl};
    std::vector<sh::CompileRequest> requests;
    for (const sh::Target target : kTargets) {
        for (const Budget& b : kBudgets) {
            sh::CompileRequest& req = requests.emplace_back();
            req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.stage = sh::Stage::Fragment;
            req.target = target;
            req.profile = "low";
            req.entry = "fsLit<" + std::to_string(b.variant & ~(1u << 30)) + ">";
            if ((b.variant & 1u << 30) != 0) req.defines = {"JAGE_GI_BOUNCE=1"};  // kLitBounce is a define, no part of the entry
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    std::size_t over = 0, at_request = 0;
    for (const sh::Target target : kTargets) {
        for (const Budget& b : kBudgets) {
            const sh::CompileRequest& req = requests[at_request];
            const sh::CompileResult& r = results[at_request++];
            if (!r.ok) std::printf("    %s %s: %s\n", req.entry.c_str(), std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            if (!r.ok) continue;
            if (target == sh::Target::Metal) {
                const bool penumbra = std::string_view(reinterpret_cast<const char*>(r.code.data()), r.code.size()).find("shadow_levels_penumbra") != std::string_view::npos;
                if (penumbra) std::printf("    %s metal: the low profile compiled the variable penumbra\n", req.entry.c_str());
                JAGE_CHECK(!penumbra);
            }
            std::uint64_t size = r.code.size(), most = target == sh::Target::Metal ? b.metal_bytes : b.hlsl_bytes;
            const char* unit = "bytes";
            if (target == sh::Target::Spirv) {
                size = spirv_instructions(r.code);
                most = b.spirv_instructions;
                unit = "instructions";
            }
            std::printf("    %s (%s) %s: %llu %s, at most %llu\n", req.entry.c_str(), b.form, std::string(sh::target_name(target)).c_str(), static_cast<unsigned long long>(size), unit,
                        static_cast<unsigned long long>(most));
            if (size > most) ++over;
        }
    }
    // the penumbra follows the profile's rule (ProfileRules::shadow_penumbra, JAGE_SHADOW_PENUMBRA), which the renderer reads too
    JAGE_CHECK(!sh::profile_rules("low").shadow_penumbra && sh::profile_rules("").shadow_penumbra);
    sh::CompileRequest desktop;
    desktop.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
    desktop.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    desktop.stage = sh::Stage::Fragment;
    desktop.target = sh::Target::Metal;
    desktop.entry = "fsLit<36714625>";
    const sh::CompileResult d = compile_file(desktop);
    JAGE_CHECK(d.ok && std::string_view(reinterpret_cast<const char*>(d.code.data()), d.code.size()).find("shadow_levels_penumbra") != std::string_view::npos);
    sh::set_cache_directory(previous_cache);
    JAGE_CHECK(over == 0u);
}

#if !defined(_WIN32)
// Bug: a link to a folder beside the root named <root>\x counted as inside, its backslash read as a separator.
JAGE_TEST(compile, a_folder_beside_a_shader_root_with_a_backslash_in_its_name_is_outside) {
    const jage::test::TempDir dir("shader-root-sibling");
    const std::string root = p::join(dir.path(), "root"), beside = root + "\\x", own = root + "/own\\name";
    JAGE_CHECK(p::create_directories(root) && p::create_directories(beside) && p::write_text(beside + "/secret.slang", "// secret\n"));
    JAGE_CHECK(p::create_directories(own) && p::write_text(own + "/part.slang", "// part\n"));
    JAGE_CHECK(p::create_directory_link(beside, p::join(root, "out")) && p::create_directory_link(own, p::join(root, "in")));
    JAGE_CHECK(p::exists(p::join(root, "out/secret.slang")) && !sh::inside_shader_roots(p::join(root, "out/secret.slang"), {root}));
    JAGE_CHECK(sh::inside_shader_roots(p::join(root, "in/part.slang"), {root}));
    // the folder's own path, without a link, for a file that exists and one that does not
    JAGE_CHECK(!sh::inside_shader_roots(beside + "/secret.slang", {root}) && !sh::inside_shader_roots(beside + "/missing.slang", {root}));
    JAGE_CHECK(sh::inside_shader_roots(own + "/part.slang", {root}) && sh::inside_shader_roots(own + "/missing.slang", {root}));
}
#endif

// Terrain Lit's fragments stay within their size budget: a map read or a light call that returns to a place where it was cut shows here (manual 15, "Terrain Lit")
JAGE_TEST(compile, the_terrain_lit_fragments_stay_within_their_size_budget) {
    const std::string lib = sh::engine_library_path();
    struct Budget { const char* entry; const char* define; const char* form; std::uint64_t spirv_instructions, metal_bytes, hlsl_bytes; };
    constexpr Budget kBudgets[] = {
        {"fsMain", "", "plain", 13977, 227560, 182028},
        {"fsMain", "JAGE_TERRAIN_ONE_GROUP=1", "one layer group", 13934, 227051, 181503},
        {"fsMain", "JAGE_STRAIGHT_EDGES=1", "straight shadow edges", 15162, 248706, 202627},
        {"fsMain", "JAGE_TERRAIN_CELLS=1", "stochastic", 15576, 243792, 194905},
        {"fsMainDBuffer", "", "decal buffers", 14073, 230173, 184396},
        {"fsDepthNormals", "", "depth and normals", 1944, 32683, 23231},
    };
    std::vector<sh::CompileRequest> requests;
    for (const sh::Target target : {sh::Target::Spirv, sh::Target::Metal, sh::Target::Hlsl}) {
        for (const Budget& b : kBudgets) {
            sh::CompileRequest& req = requests.emplace_back();
            req.source_path = p::join(p::join(lib, "renderer"), "terrain_lit.slang");
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.stage = sh::Stage::Fragment;
            req.target = target;
            req.entry = b.entry;
            if (*b.define != 0) req.defines = {b.define};
        }
    }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    std::size_t over = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const Budget& b = kBudgets[i % std::size(kBudgets)];
        const sh::CompileResult& r = results[i];
        const sh::Target target = requests[i].target;
        if (!r.ok) std::printf("    %s (%s) %s: %s\n", b.entry, b.form, std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        if (!r.ok) continue;
        const bool spirv = target == sh::Target::Spirv;
        const std::uint64_t size = spirv ? spirv_instructions(r.code) : r.code.size();
        const std::uint64_t most = spirv ? b.spirv_instructions : target == sh::Target::Metal ? b.metal_bytes : b.hlsl_bytes;
        std::printf("    %s (%s) %s: %llu %s, at most %llu\n", b.entry, b.form, std::string(sh::target_name(target)).c_str(), static_cast<unsigned long long>(size), spirv ? "instructions" : "bytes",
                    static_cast<unsigned long long>(most));
        if (size > most) ++over;
    }
    JAGE_CHECK(over == 0u);
}

// Bug: a stage held the search for the ground's three cells once for each corner of a quad and for its relief, up to eight times.
// What the cells may add to a stage, over the same stage without them (manual 42, "Sampling the surface from a mesh graph").
JAGE_TEST(compile, a_stage_searches_the_grounds_cells_once) {
    const std::string lib = sh::engine_library_path();
    struct Reader { const char* file; const char* entry; sh::Stage stage; const char* define; std::uint64_t spirv, dxil; };
    constexpr Reader kReaders[] = {{"plain_lit_plants.slang", "vsPlainPlants", sh::Stage::Vertex, "JAGE_TERRAIN_SAMPLE_CELLS=1", 2400, 1700},
                                   {"terrain_cdlod.slang", "fsTerrain", sh::Stage::Fragment, "JAGE_TERRAIN_CELLS=1", 1500, 1250}};
    std::vector<sh::Target> targets{sh::Target::Spirv};
    std::string why;
    if (sh::target_compiles(sh::Target::Dxil, why)) targets.push_back(sh::Target::Dxil);
    else std::printf("    no DXIL: %s\n", why.c_str());
    std::vector<sh::CompileRequest> requests;
    for (const sh::Target target : targets)
        for (const Reader& reader : kReaders)
            for (const bool cells : {false, true}) {
                sh::CompileRequest& req = requests.emplace_back();
                req.source_path = p::join(p::join(lib, "renderer"), reader.file);
                req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.stage = reader.stage;
                req.target = target;
                req.entry = reader.entry;
                if (cells) req.defines = {reader.define};
            }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    const auto instructions = [](const sh::CompileResult& r, sh::Target target) -> std::uint64_t {
        sh::DxilMetrics m;
        std::string error;
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        if (!r.ok || target == sh::Target::Spirv) return r.ok ? spirv_instructions(r.code) : 0u;
        return sh::dxil_metrics(r.code, m, error) ? m.instructions : 0u;
    };
    for (std::size_t i = 0; i + 1 < requests.size(); i += 2) {
        const Reader& reader = kReaders[i / 2 % std::size(kReaders)];
        const sh::Target target = requests[i].target;
        const std::uint64_t plain = instructions(results[i], target), cells = instructions(results[i + 1], target), most = target == sh::Target::Spirv ? reader.spirv : reader.dxil;
        std::printf("    %s %s: %llu instructions, %llu with the cells, which may add %llu\n", reader.entry, std::string(sh::target_name(target)).c_str(), static_cast<unsigned long long>(plain),
                    static_cast<unsigned long long>(cells), static_cast<unsigned long long>(most));
        JAGE_CHECK(plain != 0u && cells > plain && cells - plain <= most);
    }
}

// Bug: with gi.bounce off the cells' light reads stayed in every forward fragment behind a switch and cost up to 0.77 ms of a frame.
JAGE_TEST(compile, the_bounce_read_is_only_in_the_fragments_compiled_for_it) {
    const std::string lib = sh::engine_library_path();
    const std::pair<const char*, const char*> kFragments[] = {
        {"lit.slang", "fsLit<12416>"}, {"lit.slang", "fsLit<36712576>"}, {"ground_splat.slang", "fsGroundSplatLit<12416>"}, {"hlod.slang", "fsHlod<12288>"}, {"impostor.slang", "fsImpostor<12288>"},
        {"particles.slang", "fsMain"}, {"terrain_lit.slang", "fsMain"}, {"terrain_cdlod.slang", "fsTerrain"}, {"water.slang", "fsMain0"}, {"decal.slang", "fsScreenSpace<0>"}};
    std::vector<sh::CompileRequest> requests;
    for (const auto& [file, entry] : kFragments)
        for (const bool on : {false, true}) {
            sh::CompileRequest& req = requests.emplace_back();
            req.source_path = p::join(p::join(lib, "renderer"), file);
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.stage = sh::Stage::Fragment;
            req.target = sh::Target::Metal;
            req.entry = entry;
            if (on) req.defines = {"JAGE_GI_BOUNCE=1"};
        }
    const std::vector<sh::CompileResult> results = compile_files(requests);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const sh::CompileResult& r = results[i];
        const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        const bool on = (i & 1u) != 0, reads = text.find("bounce_cell") != std::string_view::npos, gathers = text.find("jage_gathered") != std::string_view::npos;
        std::printf("    %s %s %s: %zu bytes%s%s\n", kFragments[i / 2].first, requests[i].entry.c_str(), on ? "with gi.bounce" : "without", r.code.size(), reads ? ", reads the cells' light" : "", r.ok ? "" : r.diagnostics.c_str());
        JAGE_CHECK(r.ok && reads == on && (on || !gathers));
        if (i == 1) JAGE_CHECK(gathers);  // the desktop Lit reads the final gather with the bounce
    }
}

// Bug: the clipmap's lookup read a texel, decided, and read the next: its way test and the search behind it cost half of the lookup on dense grass.
JAGE_TEST(compile, the_clipmap_lookup_reads_every_texel_before_its_first_decision) {
    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = p::join(p::join(lib, "renderer"), "lit.slang");
    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    req.entry = "fsLit<12416>";
    const sh::CompileResult r = compile_file(req);
    if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
    // a function's body by the start of its name; the definition is the first one followed by a brace
    const auto body = [&](std::string_view name) {
        for (std::size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1)) {
            const std::size_t open = text.find_first_of(";{", at);
            if (open != std::string_view::npos && text[open] == '{') return text.substr(open, text.find("\n}", open) - open);
        }
        return std::string_view{};
    };
    const std::string_view way = body(" way_shut"), level = body(" sample_level"), all = body(" clipmap_indirect");
    const std::size_t decides = level.find("way_shut"), last_read = level.rfind(".read(");
    const std::size_t band = all.find("level_band"), samples = all.find("sample_level");
    std::printf("    way_shut %zu bytes, sample_level %zu bytes, last read at %zu, first way test at %zu, the level's band at %zu of its call at %zu\n", way.size(), level.size(), last_read, decides, band, samples);
    JAGE_CHECK(!way.empty() && way.find(".read(") == std::string_view::npos);
    JAGE_CHECK(decides != std::string_view::npos && last_read != std::string_view::npos && last_read < decides);
    // two texels a cell, the sky and the word with its voxels and its reach, and no word through the thread's memory, as a packed unorm goes on Apple's cards
    JAGE_CHECK(last_read != std::string_view::npos && level.find(".read(") == last_read && !body(" reach_word").empty() && body(" reach_word").find("unorm4x8") == std::string_view::npos);
    // a point with no solid voxel round it asks for no way
    JAGE_CHECK(decides != std::string_view::npos && level.substr(last_read, decides - last_read).find("== 0U)") != std::string_view::npos);
    // the levels that do not reach a point are passed before one is read, in a loop of their own
    JAGE_CHECK(band != std::string_view::npos && samples != std::string_view::npos && band < samples && all.substr(band, samples - band).find("break;") != std::string_view::npos);
}

// Volume-qualified roots work through ShaderRoots and compile when the platform declares named volumes, while cross-volume and climbing paths are refused.
JAGE_TEST(compile, named_volume_shader_roots_accept_inside_and_refuse_cross_volume_and_climbing) {
    struct VolumeShaderTree final : p::MountedTree {
        std::map<std::string, std::string> files;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(std::string(rel));
            if (it == files.end()) return false;
            out.assign(it->second.begin(), it->second.end());
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            if (rel.empty() || rel == "shaders" || rel == "shaders/common" || rel == "outside") {
                out.directory = true; out.size = 0; out.modified_ns = 1; return true;
            }
            const auto it = files.find(std::string(rel));
            if (it == files.end()) return false;
            out.directory = false; out.size = it->second.size(); out.modified_ns = 1; return true;
        }
        bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
    };
    const auto vol = std::make_shared<VolumeShaderTree>();
    vol->files["shaders/common/color.slang"] = "static const float4 kColor = float4(0.25, 0.5, 0.75, 1.0);\n";
    vol->files["shaders/main.slang"] = "#include \"vol:/shaders/common/color.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return kColor; }\n";
    vol->files["shaders/cross.slang"] = "#include \"other:/secret.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(1, 0, 0, 1); }\n";
    vol->files["shaders/climb.slang"] = "#include \"../outside/secret.slang\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(1, 0, 0, 1); }\n";
    vol->files["outside/secret.slang"] = "static const float kSecret = 1.0; // SECRET_VOL_CLIMB\n";
    const auto other = std::make_shared<VolumeShaderTree>();
    other->files["secret.slang"] = "static const float kOtherSecret = 1.0; // SECRET_VOL_OTHER\n";
    const jage::test::TempDir cache_tmp("shader-named-volumes");
    const std::string previous_cache = sh::cache_directory();
    sh::set_cache_directory(cache_tmp.path());
    const p::ScopedNamedVolumes enable(true);
    p::mount("vol:/", vol);
    p::mount("other:/", other);
    struct Cleanup {
        std::string prev_cache;
        ~Cleanup() { p::unmount("vol:/"); p::unmount("other:/"); sh::set_cache_directory(prev_cache); }
    } cleanup{previous_cache};

    JAGE_CHECK(sh::inside_shader_roots("vol:/shaders/main.slang", {"vol:/shaders"}));
    JAGE_CHECK(sh::inside_shader_roots("vol:/shaders/missing.slang", {"vol:/shaders"}));
    JAGE_CHECK(sh::inside_shader_roots("vol:/shaders/main.slang", {"vol:/"}));
    JAGE_CHECK(!sh::inside_shader_roots("vol:/shaders/../outside/secret.slang", {"vol:/shaders"}));
    JAGE_CHECK(!sh::inside_shader_roots("other:/secret.slang", {"vol:/shaders"}));
    JAGE_CHECK(!sh::inside_shader_roots("other:/secret.slang", {"vol:/"}));

    auto req_for = [](const char* path) {
        sh::CompileRequest r;
        r.source_path = path;
        r.search_paths = {"vol:/shaders"};
        r.entry = "fsMain";
        r.stage = sh::Stage::Fragment;
        r.target = sh::Target::Spirv;
        return r;
    };
    const sh::CompileResult ok = sh::compile(req_for("vol:/shaders/main.slang"));
    if (!ok.ok) std::printf("    vol main: %s\n", ok.diagnostics.c_str());
    JAGE_CHECK(ok.ok && !ok.code.empty());
    const sh::CompileResult cross = sh::compile(req_for("vol:/shaders/cross.slang"));
    JAGE_CHECK(!cross.ok && cross.diagnostics.find("include \"other:/secret.slang\" is outside the shader roots") != std::string::npos &&
               cross.diagnostics.find("SECRET_VOL_OTHER") == std::string::npos);
    const sh::CompileResult climb = sh::compile(req_for("vol:/shaders/climb.slang"));
    JAGE_CHECK(!climb.ok && climb.diagnostics.find("include \"../outside/secret.slang\" is outside the shader roots") != std::string::npos &&
               climb.diagnostics.find("SECRET_VOL_CLIMB") == std::string::npos);
    const sh::CompileResult outside_src = sh::compile(req_for("other:/secret.slang"));
    JAGE_CHECK(!outside_src.ok && outside_src.diagnostics.find("shader \"secret.slang\" is outside the shader roots") != std::string::npos);
}

// Local shader derivation cache LRU size bound, low-water mark, mtime hit promotion, user-cache scope and stale temp cleanup.
// the set an engine package brings answers an unchanged shader without a compile and fills the cache; a changed text never takes its entry
JAGE_TEST(compile, the_engines_compiled_shaders_answer_after_the_cache_and_never_for_a_changed_text) {
    const jage::test::TempDir dir("shader-set");
    const std::string source = dir.child("tint.slang"), first = dir.child("first"), second = dir.child("second"), set = dir.child("set");
    struct Restore {
        std::string cache = sh::cache_directory(), shipped = sh::shipped_directory();
        ~Restore() { sh::set_cache_directory(cache); sh::set_shipped_directory(shipped); }
    } restore;
    const auto write = [&](const char* red) { return p::write_text(source, std::string("[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(") + red + ", 0.25, 0.5, 1.0); }\n"); };
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path()};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    sh::set_shipped_directory(set);
    sh::set_cache_directory(first);
    JAGE_CHECK(write("0.125"));
    const sh::CompileResult made = sh::compile(req);
    JAGE_CHECK(made.ok && !made.from_cache);
    const std::string name = sh::key_hex(made.key) + ".bin";
    const jage::core::Command* command = jage::core::find_command("shader-set");
    JAGE_CHECK(command != nullptr);
    if (command == nullptr) return;
    const std::string_view fill[] = {"--out", set, "--cache", first}, check[] = {"--check", set, "--cache", second};
    JAGE_CHECK(jage::core::run_command(*command, fill) == 0);
    std::vector<std::uint8_t> cached, held;
    JAGE_CHECK(p::read_file(p::join(first, name), cached) && p::read_file(p::join(set, name), held) && cached == held);

    const std::uint64_t before = sh::shipped_hits();
    sh::set_cache_directory(second);
    const sh::CompileResult hit = sh::compile(req);
    JAGE_CHECK(hit.ok && hit.from_cache && hit.key == made.key && hit.code == made.code && sh::shipped_hits() == before + 1);
    JAGE_CHECK(p::read_file(p::join(second, name), held) && cached == held && jage::core::run_command(*command, check) == 0);

    JAGE_CHECK(write("0.375"));
    const sh::CompileResult changed = sh::compile(req);
    JAGE_CHECK(changed.ok && !changed.from_cache && changed.key != made.key && sh::shipped_hits() == before + 1);
    JAGE_CHECK(jage::core::run_command(*command, check) == 1);  // the set lacks the changed shader
    // a cut entry never answers and never enters a set
    cached.resize(cached.size() / 2);
    JAGE_CHECK(p::write_file(p::join(first, name), cached) && jage::core::run_command(*command, fill) == 1);
}

// Bug: a program with the compiler in a built game's folder looked for the shader's text, which no game ships, and used nothing of its pack.
JAGE_TEST(compile, a_program_that_withholds_its_compiler_answers_from_a_pack_without_the_sources) {
    const jage::test::TempDir dir("shader-withheld");
    struct Restore {
        std::string library = sh::engine_library_path(), cache = sh::cache_directory(), pack = sh::precompiled_directory();
        ~Restore() {
            sh::withhold_compiler(false);
            sh::set_precompiled_directory(pack);
            sh::set_cache_directory(cache);
            sh::set_engine_library_path(library);
        }
    } restore;
    const bool compiler = sh::compiler_available();
    const std::string library = dir.child("library"), pack = dir.child("pack"), folder = p::join(library, "renderer");
    JAGE_CHECK(p::create_directories(folder) && p::create_directories(pack));
    sh::set_cache_directory(dir.child("cache"));
    sh::set_engine_library_path(library);
    sh::CompileRequest req;
    req.source_path = p::join(folder, "tint.slang");
    req.search_paths = {folder};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    JAGE_CHECK(p::write_text(req.source_path, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return 0.5; }\n"));
    const sh::PackedRequest rows[] = {{req, 21}};
    std::vector<std::uint8_t> index;
    std::string error;
    JAGE_CHECK(sh::make_request_index(rows, index, error) && p::write_file(p::join(pack, sh::kRequestIndexFile), index));
    sh::CompileResult blob;
    blob.ok = true;
    blob.code = {21, 2, 3, 7};
    JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(21) + ".bin"), sh::compiled_entry(blob)) && p::remove_file(req.source_path));
    sh::set_precompiled_directory(pack);
    if (compiler) {
        const sh::CompileResult unread = sh::compile(req);
        JAGE_CHECK(!unread.ok && unread.diagnostics.find("cannot read") != std::string::npos && !sh::has_request_index());
    }
    sh::withhold_compiler();
    const sh::CompileResult hit = sh::compile(req);
    JAGE_CHECK(!sh::compiler_available() && sh::has_request_index() && hit.ok && hit.from_cache && hit.key == 21 && hit.code == blob.code);
    // what the pack lacks is a miss, named in the file the tests of a built game read
    sh::CompileRequest other = req;
    other.defines = {"MORE=1"};
    const sh::CompileResult miss = sh::compile(other);
    JAGE_CHECK(!miss.ok && miss.missing && p::exists(sh::missing_requests_file()));
    sh::withhold_compiler(false);
    JAGE_CHECK(sh::compiler_available() == compiler);
}

// Bug: a cache that takes no entry, as on a full disk, was silent: every start compiled everything again and nobody heard why.
JAGE_TEST(compile, an_entry_the_cache_does_not_take_is_counted_once_and_said_once) {
    const jage::test::TempDir dir("shader-store-shut");
    const std::string source = dir.child("tint.slang"), shut = p::join(dir.child("file"), "shaders");
    struct Restore {
        std::string cache = sh::cache_directory();
        void* user = nullptr;
        jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
        ~Restore() { p::detail::set_free_disk_bytes(-1); sh::set_cache_directory(cache); jage::core::set_diagnostic_sink(sink, user); }
    } restore;
    struct Said { std::string dir; std::vector<std::string> errors; } said{shut, {}};
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        auto& s = *static_cast<Said*>(to);
        if (d.severity == jage::core::Severity::Error && d.message.find(s.dir) != std::string_view::npos) s.errors.emplace_back(d.message);
    }, &said);
    p::detail::set_free_disk_bytes(300'000);
    JAGE_CHECK(p::write_text(dir.child("file"), "no folder"));
    sh::set_cache_directory(shut);
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path()};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    const std::uint64_t before = sh::cache_write_failures();
    for (const char* red : {"0.125", "0.375", "0.125"}) {
        JAGE_CHECK(p::write_text(source, std::string("[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(") + red + ", 0.5, 0.5, 1.0); }\n"));
        const sh::CompileResult made = sh::compile(req);
        JAGE_CHECK(made.ok && !made.code.empty());
    }
    JAGE_CHECK(sh::cache_write_failures() == before + 2);
    // the store says it once a process, the files under it nothing
    JAGE_CHECK(said.errors.size() == (before == 0 ? 1u : 0u) && (before != 0 || said.errors[0].find("cannot be written: its disk is full, 0.3 MB free") != std::string::npos));
}

// The set also holds the graphics pipelines its builds' drivers took: every build's together, and the check names a pipeline it lacks.
JAGE_TEST(compile, the_engines_set_holds_the_made_pipelines_of_every_build_and_its_check_misses_none) {
    const jage::test::TempDir dir("shader-set-pipelines");
    const std::string first = dir.child("first"), second = dir.child("second"), set = dir.child("set"), made_name(sh::kMadePipelinesFile);
    JAGE_CHECK(p::create_directories(first) && p::create_directories(second));
    const std::string source = dir.child("tint.slang"), cache = sh::cache_directory();
    JAGE_CHECK(p::write_text(source, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.125, 0.25, 0.5, 1.0); }\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path()};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Spirv;
    for (const std::string& folder : {first, second}) {
        sh::set_cache_directory(folder);
        JAGE_CHECK(sh::compile(req).ok);
    }
    sh::set_cache_directory(cache);
    const jage::core::Command* command = jage::core::find_command("shader-set");
    JAGE_CHECK(command != nullptr);
    if (command == nullptr) return;
    const std::string_view fill[] = {"--out", set, "--cache", first, "--cache", second}, check[] = {"--check", set, "--cache", second};
    JAGE_CHECK(sh::write_made_pipelines(p::join(first, made_name), {"d3d12", {7, 0xFFFF'FFFF'FFFF'FFFFull}}) && sh::write_made_pipelines(p::join(second, made_name), {"d3d12", {7, 9}}));
    JAGE_CHECK(jage::core::run_command(*command, fill) == 0);
    sh::MadePipelines held;
    JAGE_CHECK(sh::read_made_pipelines(p::join(set, made_name), held) && held.backend == "d3d12" && held.hashes == std::set<std::uint64_t>({7, 9, 0xFFFF'FFFF'FFFF'FFFFull}));
    JAGE_CHECK(jage::core::run_command(*command, check) == 0);
    JAGE_CHECK(sh::write_made_pipelines(p::join(second, made_name), {"d3d12", {7, 10}}) && jage::core::run_command(*command, check) == 1);
    // a cut file is none; one of another backend, engine or DXC library proves nothing here; each leaves what was read before it
    std::string text, why;
    JAGE_CHECK(p::read_text(p::join(set, made_name), text));
    const std::size_t owner = text.find('\n') + 1, owner_end = text.find('\n', owner), engine = text.find(' ', owner) + 1, dxc = text.rfind(' ', owner_end) + 1;
    const auto refused = [&](const std::string& content, std::string_view reason) {
        why.clear();
        const bool ok = p::write_text(p::join(first, made_name), content) && !sh::read_made_pipelines(p::join(first, made_name), held, &why) && held.hashes.size() == 3 &&
                        why.find(reason) != std::string::npos && jage::core::run_command(*command, fill) == 1;
        std::printf("    %s\n", why.c_str());
        return ok;
    };
    JAGE_CHECK(refused(text.substr(0, text.size() - 3), "no list of made pipelines"));
    JAGE_CHECK(refused(std::string(text).replace(engine, dxc - 1 - engine, "ffffffffffff"), "of the engine ffffffffffff"));
    JAGE_CHECK(refused(std::string(text).replace(owner, engine - 1 - owner, "vulkan"), "of the backend vulkan, not of d3d12"));
    if (text.substr(dxc, owner_end - dxc) == "-") std::printf("    the DXC part of the owner: skipped, this program has no DXC library\n");
    else JAGE_CHECK(refused(std::string(text).replace(dxc, owner_end - dxc, "0000000000000000"), "another DXC library"));
}

JAGE_TEST(compile, shader_cache_lru_bound_evicts_oldest_and_keeps_newest) {
    std::uint64_t parsed = 0;
    JAGE_CHECK(sh::parse_cache_size("512M", parsed) && parsed == (std::uint64_t{512} << 20));
    JAGE_CHECK(sh::parse_cache_size("2g", parsed) && parsed == (std::uint64_t{2} << 30));
    JAGE_CHECK(sh::parse_cache_size("4096", parsed) && parsed == 4096);
    JAGE_CHECK(sh::parse_cache_size("0", parsed) && parsed == 0);
    JAGE_CHECK(!sh::parse_cache_size("", parsed) && !sh::parse_cache_size("abc", parsed) && !sh::parse_cache_size("99999999999999999999T", parsed));

    const jage::test::TempDir dir_tmp("shader-cache-lru");
    const std::string src_dir = dir_tmp.child("src");
    const std::string cache_dir = dir_tmp.child("cache");
    const std::string pack_dir = dir_tmp.child("pack-cache");
    JAGE_CHECK(p::create_directories(src_dir) && p::create_directories(cache_dir) && p::create_directories(pack_dir));

    const std::string prev_cache = sh::cache_directory();
    const bool prev_explicit = sh::cache_max_bytes_explicit();
    const std::uint64_t prev_max = sh::cache_max_bytes();
    std::string prev_env;
    const bool had_env = p::get_env("JAGE_SHADER_CACHE_MAX_BYTES", prev_env);
    struct Restore {
        std::string cache;
        bool had_explicit;
        std::uint64_t max_bytes;
        bool had_env;
        std::string env;
        ~Restore() {
            sh::set_cache_directory(cache);
            if (had_env) (void)p::set_env("JAGE_SHADER_CACHE_MAX_BYTES", env);
            else (void)p::unset_env("JAGE_SHADER_CACHE_MAX_BYTES");
            if (had_explicit) sh::set_cache_max_bytes(max_bytes);
            else sh::reset_cache_max_bytes();
        }
    } restore{prev_cache, prev_explicit, prev_max, had_env, prev_env};

    sh::set_cache_directory(cache_dir);
    sh::set_cache_max_bytes(0);

    auto make_shader = [&](int idx) -> sh::CompileResult {
        const std::string file = p::join(src_dir, "s" + std::to_string(idx) + ".slang");
        const std::string body = "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(" + std::to_string(idx) + ".0, 0.25, 0.5, 1.0); }\n";
        JAGE_CHECK(p::write_text(file, body));
        sh::CompileRequest req;
        req.source_path = file;
        req.search_paths = {src_dir};
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        return sh::compile(req);
    };

    std::vector<std::uint64_t> keys;
    std::vector<std::string> files;
    std::vector<std::uint64_t> sizes;
    for (int i = 0; i < 10; ++i) {
        const sh::CompileResult r = make_shader(i);
        JAGE_CHECK(r.ok && !r.code.empty());
        const std::string path = p::join(cache_dir, sh::key_hex(r.key) + ".bin");
        p::FileInfo st;
        JAGE_CHECK(p::stat(path, st));
        keys.push_back(r.key);
        files.push_back(path);
        sizes.push_back(st.size);
    }

    // Stamp distinct older mtimes on entries 0..9, plus non-blob and temp files.
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    for (int i = 0; i < 10; ++i) {
        const std::int64_t stamp = now_ns - static_cast<std::int64_t>(200 - i * 15) * 1'000'000'000LL;
        JAGE_CHECK(p::set_modified_time(files[static_cast<std::size_t>(i)], stamp));
    }
    const std::string missing_file = p::join(cache_dir, "missing.txt");
    const std::string stale_tmp = p::join(cache_dir, "0123456789abcdef.bin.tmp-stale1");
    const std::string fresh_tmp = p::join(cache_dir, "0123456789abcdef.bin.tmp-fresh1");
    JAGE_CHECK(p::write_text(missing_file, "keep me\n"));
    JAGE_CHECK(p::write_text(stale_tmp, "old"));
    JAGE_CHECK(p::write_text(fresh_tmp, "new"));
    const std::int64_t stale_stamp = now_ns - 7200LL * 1'000'000'000LL;
    JAGE_CHECK(p::set_modified_time(stale_tmp, stale_stamp));

    // Reading entry 0 promotes its mtime so it survives ahead of untouched older entries.
    sh::CompileResult promoted;
    JAGE_CHECK(sh::read_entry(keys[0], promoted) && promoted.ok && !promoted.code.empty());

    // Bound of 8 blobs: low-water mark (7/8) trims down to <= 7 blobs so the next write skips listing.
    const std::uint64_t unit = sizes[0];
    const std::uint64_t bound = unit * 8;
    const std::uint64_t low_water = bound - (bound >> 3);
    sh::set_cache_max_bytes(bound);
    const std::uint64_t scans_before = sh::cache_trim_scans();
    const sh::CompileResult tenth = make_shader(10);
    JAGE_CHECK(tenth.ok && !tenth.code.empty());
    const std::string tenth_path = p::join(cache_dir, sh::key_hex(tenth.key) + ".bin");

    const std::uint64_t scans_after_first = sh::cache_trim_scans();
    const sh::CacheStats after = sh::cache_stats(cache_dir);
    JAGE_CHECK(scans_after_first == scans_before + 1 && after.bytes <= low_water && after.entries <= 7);
    for (int i = 1; i <= 4; ++i) {
        sh::CompileResult gone;
        JAGE_CHECK(!p::exists(files[static_cast<std::size_t>(i)]) && !sh::read_entry(keys[static_cast<std::size_t>(i)], gone));
    }
    sh::CompileResult check0, check9, check10;
    JAGE_CHECK(p::exists(files[0]) && sh::read_entry(keys[0], check0) && check0.ok && !check0.code.empty());
    JAGE_CHECK(p::exists(files[9]) && sh::read_entry(keys[9], check9) && check9.ok && !check9.code.empty());
    JAGE_CHECK(p::exists(tenth_path) && sh::read_entry(tenth.key, check10) && check10.ok && !check10.code.empty());
    JAGE_CHECK(p::exists(missing_file) && !p::exists(stale_tmp) && p::exists(fresh_tmp));

    // Next small write fits inside the headroom between low_water and bound without scanning the directory again.
    const sh::CompileResult eleventh = make_shader(11);
    JAGE_CHECK(eleventh.ok && !eleventh.code.empty() && sh::cache_trim_scans() == scans_after_first);

    // Environment override is honoured when no explicit process limit is set, and non-user cache dirs skip auto-eviction.
    sh::reset_cache_max_bytes();
    JAGE_CHECK(p::set_env("JAGE_SHADER_CACHE_MAX_BYTES", "12M"));
    JAGE_CHECK(sh::cache_max_bytes() == (std::uint64_t{12} << 20));
    JAGE_CHECK(p::set_env("JAGE_SHADER_CACHE_MAX_BYTES", "1000"));
    sh::set_cache_directory(pack_dir);
    for (int i = 20; i < 25; ++i) JAGE_CHECK(make_shader(i).ok);
    JAGE_CHECK(sh::cache_stats(pack_dir).entries == 5);
    JAGE_CHECK(p::set_env("JAGE_SHADER_CACHE_MAX_BYTES", "0"));
    JAGE_CHECK(sh::cache_max_bytes() == 0);

    // Explicit trim to 0 removes all .bin blobs and leaves non-blob files intact.
    const sh::CacheStats emptied = sh::trim_cache(0, cache_dir);
    JAGE_CHECK(emptied.ok && emptied.entries == 0 && emptied.bytes == 0 && emptied.removed_entries >= 1 && p::exists(missing_file));
}

// Concurrent writers and trimmers under a tight bound never corrupt blobs, and blocking trim reports .trim.lock contention.
JAGE_TEST(compile, shader_cache_concurrent_writers_and_trimmers_stay_consistent) {
    const jage::test::TempDir dir_tmp("shader-cache-race");
    const std::string src_dir = dir_tmp.child("src");
    const std::string cache_dir = dir_tmp.child("cache");
    JAGE_CHECK(p::create_directories(src_dir) && p::create_directories(cache_dir));

    const std::string prev_cache = sh::cache_directory();
    const bool prev_explicit = sh::cache_max_bytes_explicit();
    const std::uint64_t prev_max = sh::cache_max_bytes();
    struct Restore {
        std::string cache;
        bool had_explicit;
        std::uint64_t max_bytes;
        ~Restore() {
            sh::set_cache_directory(cache);
            if (had_explicit) sh::set_cache_max_bytes(max_bytes);
            else sh::reset_cache_max_bytes();
        }
    } restore{prev_cache, prev_explicit, prev_max};

    sh::set_cache_directory(cache_dir);
    sh::set_cache_max_bytes(0);

    constexpr int kShaders = 12;
    std::vector<sh::CompileRequest> reqs;
    for (int i = 0; i < kShaders; ++i) {
        const std::string file = p::join(src_dir, "c" + std::to_string(i) + ".slang");
        const std::string body = "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(" + std::to_string(i) + ".0, 0.5, 0.25, 1.0); }\n";
        JAGE_CHECK(p::write_text(file, body));
        sh::CompileRequest req;
        req.source_path = file;
        req.search_paths = {src_dir};
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        reqs.push_back(std::move(req));
    }

    // Holding .trim.lock lets automatic writes succeed without blocking while explicit trim reports contention.
    const sh::CompileResult first = sh::compile(reqs[0]);
    JAGE_CHECK(first.ok && !first.code.empty());
    p::FileInfo st0;
    JAGE_CHECK(p::stat(p::join(cache_dir, sh::key_hex(first.key) + ".bin"), st0));
    const std::uint64_t tight_bound = st0.size * 3;
    sh::set_cache_max_bytes(tight_bound);
    {
        p::FileLock held;
        JAGE_CHECK(held.acquire(p::join(cache_dir, ".trim.lock")));
        const sh::CompileResult second = sh::compile(reqs[1]);
        JAGE_CHECK(second.ok && !second.code.empty());
        sh::CompileResult read_back;
        JAGE_CHECK(sh::read_entry(second.key, read_back) && read_back.ok);
        const sh::CacheStats contended = sh::trim_cache(0, cache_dir, {}, 30);
        JAGE_CHECK(!contended.ok && contended.error.find(".trim.lock") != std::string::npos);
    }

    // Four concurrent worker threads compiling, reading and trimming against the same bounded folder.
    std::atomic<int> failures{0};
    std::vector<jage::test::Thread> workers;
    workers.reserve(4);
    for (int w = 0; w < 4; ++w) {
        workers.emplace_back([&, w] {
            for (int i = w; i < kShaders; i += 4) {
                const sh::CompileResult r = sh::compile(reqs[static_cast<std::size_t>(i)]);
                if (!r.ok || r.code.empty()) failures.fetch_add(1, std::memory_order_relaxed);
                sh::CompileResult hit;
                (void)sh::read_entry(r.key, hit);
                if ((i % 3) == 0) (void)sh::trim_cache(tight_bound, cache_dir);
            }
        });
    }
    for (jage::test::Thread& t : workers) t.join();
    JAGE_CHECK(failures.load() == 0);

    const sh::CacheStats final_stats = sh::trim_cache(tight_bound, cache_dir);
    JAGE_CHECK(final_stats.ok && final_stats.bytes <= tight_bound && final_stats.entries > 0);
    std::vector<p::FileInfo> remaining;
    JAGE_CHECK(p::list_directory(cache_dir, remaining));
    for (const p::FileInfo& f : remaining) {
        if (f.directory || f.name.size() != 20 || !f.name.ends_with(".bin")) continue;
        const std::uint64_t key = std::strtoull(f.name.substr(0, 16).c_str(), nullptr, 16);
        sh::CompileResult decoded;
        JAGE_CHECK(sh::read_entry(key, decoded) && decoded.ok && !decoded.code.empty());
    }
}

JAGE_TEST(compile, the_visibility_mask_uses_both_depth_pyramids) {
    const std::string lib = sh::engine_library_path();
    const auto renderer = p::join(lib, "renderer");
    const sh::Target targets[] = {sh::Target::Spirv, sh::Target::Metal
#if defined(_WIN32)
                                  , sh::Target::Dxil
#endif
    };
    for (const auto target : targets) for (const auto* entry : {"fsHorizon", "fsUpsample"}) for (bool texture : {false, true}) {
        sh::CompileRequest req;
        req.source_path = p::join(renderer, "ambient_occlusion.slang");
        req.search_paths = {p::join(lib, "rhi"), renderer};
        req.entry = entry;
        req.stage = sh::Stage::Fragment;
        req.target = target;
        if (texture) req.defines.emplace_back("JAGE_PYRAMID_TEXTURE=1");
        const auto r = sh::compile(req);
        const auto* name = target == sh::Target::Dxil ? "DXIL" : target == sh::Target::Spirv ? "SPIR-V" : "Metal";
        if (!r.ok) std::printf("    %s %s: %s\n", name, entry, r.diagnostics.c_str());
        JAGE_CHECK(r.ok && !r.code.empty());
        if (!r.ok) continue;
        std::uint64_t instructions = 0;
        if (target == sh::Target::Spirv) instructions = spirv_instructions(r.code);
        if (target == sh::Target::Dxil) {
            sh::DxilMetrics metrics;
            std::string error;
            const bool read = sh::dxil_metrics(r.code, metrics, error);
            JAGE_CHECK(read && metrics.indexable_arrays.empty());
            if (read) instructions = metrics.instructions;
        }
        JAGE_CHECK(target == sh::Target::Metal || instructions > 0);
        std::printf("    AO %s %s %s: %zu bytes", name, entry, texture ? "texture" : "buffer", r.code.size());
        if (instructions > 0) std::printf(", %llu instructions", static_cast<unsigned long long>(instructions));
        std::printf("\n");
        const bool buffer = std::any_of(r.bindings.begin(), r.bindings.end(), [](const sh::Binding& b) { return b.name == "gDepthPyramid"; });
        JAGE_CHECK(buffer != texture);
    }
}

JAGE_TEST(compile, unused_parameter_buffers_are_omitted_from_reflection) {
    const std::string lib = sh::engine_library_path();
    const std::string rhi_dir = p::join(lib, "rhi");
    const std::string ren_dir = p::join(lib, "renderer");
    const auto compile_entry = [&](const char* file, const char* entry, sh::Stage stage, sh::Target target) {
        sh::CompileRequest req;
        req.source_path = p::join(ren_dir, file);
        req.search_paths = {rhi_dir, ren_dir};
        req.entry = entry;
        req.stage = stage;
        req.target = target;
        return sh::compile(req);
    };
    const auto has = [](const sh::CompileResult& r, std::string_view name) {
        return std::any_of(r.bindings.begin(), r.bindings.end(), [&](const sh::Binding& b) { return b.name == name; });
    };
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::Glsl}) {
        // environment_bake.slang: only fsSkyRaster reads gSky
        const sh::CompileResult raster = compile_entry("environment_bake.slang", "fsSkyRaster", sh::Stage::Fragment, target);
        JAGE_CHECK(raster.ok && has(raster, "gSky"));
        for (const char* entry : {"fsScaleBlocks", "fsScale", "fsSky", "fsConvolve", "fsFade", "fsProjectSH"}) {
            const sh::CompileResult r = compile_entry("environment_bake.slang", entry, sh::Stage::Fragment, target);
            JAGE_CHECK(r.ok && !has(r, "gSky"));
        }
        // skybox.slang: reads gCamera and gSky, never common.slang's scene storage buffers
        for (const char* entry : {"fsSky", "fsSkyMap"}) {
            const sh::CompileResult r = compile_entry("skybox.slang", entry, sh::Stage::Fragment, target);
            JAGE_CHECK(r.ok && has(r, "gCamera") && has(r, "gSky"));
            for (const char* unused : {"gInstances", "gMaterials", "gLights", "gShadows", "gClusterLights", "gProbes", "gClusterProbes"})
                JAGE_CHECK(!has(r, unused));
        }
        // shadow.slang: reads instances, materials, shadows and camera, never lights or probes
        for (const char* entry : {"vsMain", "vsPacked"}) {
            const sh::CompileResult r = compile_entry("shadow.slang", entry, sh::Stage::Vertex, target);
            JAGE_CHECK(r.ok && has(r, "gInstances") && has(r, "gMaterials") && has(r, "gShadows") && has(r, "gCamera"));
            for (const char* unused : {"gLights", "gClusterLights", "gProbes", "gClusterProbes"}) JAGE_CHECK(!has(r, unused));
        }
        // ambient_occlusion.slang: fsHorizon reads gDepthPyramid, and fsUpsample, which searches for a face without a texel
        for (const char* entry : {"fsHorizon", "fsUpsample"}) {
            const sh::CompileResult r = compile_entry("ambient_occlusion.slang", entry, sh::Stage::Fragment, target);
            JAGE_CHECK(r.ok && has(r, "gParams") && has(r, "gDepthPyramid"));
        }
        for (const char* entry : {"fsSpatialH", "fsSpatialV", "fsTemporal"}) {
            const sh::CompileResult r = compile_entry("ambient_occlusion.slang", entry, sh::Stage::Fragment, target);
            JAGE_CHECK(r.ok && has(r, "gParams") && !has(r, "gDepthPyramid"));
        }
    }
}
