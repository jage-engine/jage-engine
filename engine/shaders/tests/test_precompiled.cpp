// A program without the shader compiler (JAGE_SHADER_CACHE_ONLY): the pack answers first, a miss fails loudly and names itself (manual 28, "Precompiled shaders").
#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

namespace sh = jage::shaders;
namespace p = jage::platform;

namespace {
struct Misses {
    std::vector<std::string> lines;
};
void on_miss(const std::string& line, void* user) { static_cast<Misses*>(user)->lines.push_back(line); }

sh::CompileRequest flat(const char* entry, sh::Stage stage) {
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = entry;
    req.stage = stage;
    req.target = sh::Target::Spirv;
    return req;
}
}  // namespace

JAGE_TEST(precompiled, a_request_the_pack_misses_fails_naming_itself_and_a_pack_entry_answers_first) {
    JAGE_CHECK(!sh::compiler_available());
    const jage::test::TempDir base_tmp_1("shader-precompiled", false);
    const std::string& base = base_tmp_1.path();
    const std::string cache = p::join(base, "cache"), pack = p::join(base, "pack"), log = p::join(base, "requests.txt");
    JAGE_CHECK(p::create_directories(cache) && p::create_directories(pack));
    sh::set_cache_directory(cache);
    sh::set_precompiled_directory(pack);
    sh::set_request_log(log);
    Misses misses;
    sh::set_miss_handler(&on_miss, &misses);

    const sh::CompileRequest vs = flat("vsMain", sh::Stage::Vertex), fs = flat("fsMain", sh::Stage::Fragment);
    // asked first whether it can answer: no, and that is no miss of the game
    std::string text;
    JAGE_CHECK(!sh::has_request_index() && !sh::answers(vs) && sh::cache_misses() == 0 && misses.lines.empty() && !p::exists(sh::missing_requests_file()));
    JAGE_CHECK(p::read_text(log, text) && text.empty());
    const sh::CompileResult miss = sh::compile(vs);
    JAGE_CHECK(!miss.ok && !miss.from_cache && miss.key != 0);
    JAGE_CHECK(miss.diagnostics.find("no precompiled shader for flat.slang vsMain (spirv") != std::string::npos);
    JAGE_CHECK(miss.diagnostics.find(sh::key_hex(miss.key)) != std::string::npos);
    JAGE_CHECK(sh::cache_misses() == 1 && misses.lines.size() == 1 && misses.lines[0] == sh::request_line(vs));
    JAGE_CHECK(p::read_text(sh::missing_requests_file(), text) && text == sh::request_line(vs) + "\n");

    // an entry in the user's cache does not answer for the pack, and the second miss of a key is counted without another report
    sh::CompileResult stored;
    stored.ok = true;
    stored.code = {3, 2, 3, 7};
    stored.bindings.push_back(sh::Binding{"gPush", sh::BindingKind::PushConstant, 0, 0, 1, 16, false});
    stored.threadgroup = {0, 0, 0};
    sh::CompileResult other = stored;
    other.code = {9, 9};
    JAGE_CHECK(p::write_file(p::join(cache, sh::key_hex(miss.key) + ".bin"), sh::compiled_entry(other)));
    const sh::CompileResult again = sh::compile(vs);
    JAGE_CHECK(!again.ok && again.missing && sh::cache_misses() == 2 && misses.lines.size() == 1);
    JAGE_CHECK(p::read_text(sh::missing_requests_file(), text) && text == sh::request_line(vs) + "\n");

    // the pack's entry answers
    JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(miss.key) + ".bin"), sh::compiled_entry(stored)));
    JAGE_CHECK(sh::answers(vs) && !sh::answers(fs) && sh::cache_misses() == 2);
    const sh::CompileResult hit = sh::compile(vs);
    JAGE_CHECK(hit.ok && hit.from_cache && !hit.missing && hit.code == stored.code && hit.bindings.size() == 1 && hit.bindings[0].name == "gPush" && hit.bindings[0].size == 16);

    // a request whose compile failed at build time answers with the build's message, no miss
    const sh::CompileResult fs_miss = sh::compile(fs);
    JAGE_CHECK(!fs_miss.ok && sh::cache_misses() == 3 && misses.lines.size() == 2);
    JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(fs_miss.key) + ".bin"), sh::failed_entry("flat.slang fsMain did not compile when the game was built")));
    const sh::CompileResult failed = sh::compile(fs);
    JAGE_CHECK(!failed.ok && failed.from_cache && failed.diagnostics == "flat.slang fsMain did not compile when the game was built" && sh::cache_misses() == 3);

    // the log names each key once with its first answer
    JAGE_CHECK(p::read_text(log, text));
    JAGE_CHECK(text == sh::key_hex(miss.key) + "\tmissing\t" + sh::request_line(vs) + "\n" + sh::key_hex(fs_miss.key) + "\tmissing\t" + sh::request_line(fs) + "\n");

    sh::set_miss_handler(nullptr, nullptr);
    sh::set_request_log("");
    sh::set_precompiled_directory("");
    JAGE_CHECK(p::remove_directory(base));
}

// Bug: a program without the compiler looked a stage up again for every material of a check that has it, with a report and without one.
JAGE_TEST(precompiled, a_check_asks_each_different_request_once_over_all_its_batches) {
    JAGE_CHECK(!sh::compiler_available());
    const jage::test::TempDir base_tmp("shader-asked-once", false);
    const std::string& base = base_tmp.path();
    const std::string cache = p::join(base, "cache"), pack = p::join(base, "pack");
    JAGE_CHECK(p::create_directories(cache) && p::create_directories(pack));
    sh::set_cache_directory(cache);
    sh::set_precompiled_directory(pack);
    sh::CompileResult stored;
    stored.ok = true;
    stored.code = {3, 2, 3, 7};
    stored.threadgroup = {0, 0, 0};
    // 70 stages the pack holds, then four it lacks: two of them differ in the quad guard alone
    constexpr std::size_t kHeld = 70, kDifferent = kHeld + 4, kMaterials = 20;
    std::vector<sh::CompileRequest> material;
    for (std::size_t i = 0; i < kHeld; ++i) {
        material.push_back(flat("vsMain", sh::Stage::Vertex));
        material.back().defines = {"JAGE_TEST_LIGHTS=" + std::to_string(20 + i)};
        sh::KeyInputs held;
        std::string error;
        JAGE_CHECK(sh::key_inputs(material.back(), held, error));
        JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(held.key) + ".bin"), sh::compiled_entry(stored)));
    }
    for (const char* lights : {"JAGE_TEST_LIGHTS=2", "JAGE_TEST_LIGHTS=4"}) {
        material.push_back(flat("fsMain", sh::Stage::Fragment));
        material.back().defines = {lights};
    }
    for (const sh::MetalQuadGuard guard : {sh::MetalQuadGuard::Off, sh::MetalQuadGuard::On}) {
        material.push_back(flat("fsMain", sh::Stage::Fragment));
        material.back().target = sh::Target::Metal;
        material.back().metal_quad_guard = guard;
    }
    std::vector<sh::CompileRequest> batch;
    for (std::size_t m = 0; m < kMaterials; ++m) batch.insert(batch.end(), material.begin(), material.end());

    std::uint64_t misses = sh::cache_misses(), repeats = sh::remembered_answers();
    sh::AskedOnce plain;
    JAGE_CHECK(plain.ask(batch) && plain.ask(batch));
    JAGE_CHECK(sh::cache_misses() == misses + 4 && sh::remembered_answers() == repeats);
    std::string text;
    JAGE_CHECK(p::read_text(sh::missing_requests_file(), text));
    for (std::size_t i = kHeld; i < kDifferent; ++i) JAGE_CHECK(text.find(sh::request_line(material[i]) + "\n") != std::string::npos);

    // with a report: asked before every different request, every material told in its order; the second batch asks nothing new
    misses = sh::cache_misses();
    repeats = sh::remembered_answers();
    std::size_t asked = 0, told = 0, wrong = 0;
    const auto go_on = [&](std::size_t) { ++asked; return true; };
    const auto tell = [&](const sh::CompileRequest& q, const sh::CompileResult& r) {
        if (&q != &batch[told % batch.size()] || r.ok != (told % kDifferent < kHeld) || r.key == 0 || r.code.capacity() != 0) ++wrong;
        ++told;
    };
    sh::AskedOnce reported;
    JAGE_CHECK(reported.ask(batch, go_on, tell) && asked == kDifferent && told == batch.size());
    JAGE_CHECK(reported.ask(batch, go_on, tell) && asked == kDifferent + 1 && told == 2 * batch.size() && wrong == 0);
    JAGE_CHECK(sh::cache_misses() == misses + 4 && sh::remembered_answers() <= repeats + kHeld);

    // the reader ends it after 64 requests: told are those in front of the first one without an answer
    asked = told = 0;
    sh::AskedOnce ended;
    JAGE_CHECK(!ended.ask(batch, [&](std::size_t done) { ++asked; return done < 64; }, tell) && asked == 65 && told == 64 && wrong == 0);
    sh::set_precompiled_directory("");
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(precompiled, a_miss_names_the_key_the_pack_holds_for_the_request_and_the_key_inputs_that_differ) {
    JAGE_CHECK(!sh::compiler_available());
    const jage::test::TempDir base_tmp("shader-key-inputs", false);
    const std::string& base = base_tmp.path();
    const std::string cache = p::join(base, "cache"), pack = p::join(base, "pack");
    JAGE_CHECK(p::create_directories(cache) && p::create_directories(pack));
    sh::set_cache_directory(cache);
    sh::set_precompiled_directory(pack);
    // the pack was built with one define set, the player asks with another
    sh::CompileRequest built = flat("vsMain", sh::Stage::Vertex), asked = built;
    built.defines = {"JAGE_TEST_LIGHTS=4"};
    asked.defines = {"JAGE_TEST_LIGHTS=8"};
    sh::KeyInputs record;
    std::string error;
    JAGE_CHECK(sh::key_inputs(built, record, error));
    JAGE_CHECK(p::write_file(p::join(pack, std::string(sh::kKeyInputsFile)), sh::key_inputs_file({record})));
    std::string file;
    JAGE_CHECK(p::read_text(p::join(pack, std::string(sh::kKeyInputsFile)), file) && file.find(base) == std::string::npos && file.find("lib:rhi/flat.slang") != std::string::npos);
    const sh::CompileResult miss = sh::compile(asked);
    JAGE_CHECK(!miss.ok && miss.missing && miss.key != record.key);
    const auto has = [&](std::string_view part) { return miss.diagnostics.find(part) != std::string::npos; };
    JAGE_CHECK(has("key " + sh::key_hex(miss.key)) && has("the pack holds key " + sh::key_hex(record.key) + " for this request"));
    JAGE_CHECK(has("define JAGE_TEST_LIGHTS: 4 in the pack, 8 here"));
    JAGE_CHECK(!has("compiler ") && !has("source "));
    if (!has("JAGE_TEST_LIGHTS: 4")) std::printf("    %s\n", miss.diagnostics.c_str());
    // a request the pack holds nothing for says so
    const sh::CompileResult other = sh::compile(flat("fsMain", sh::Stage::Fragment));
    JAGE_CHECK(!other.ok && other.diagnostics.find("the pack holds no entry for this request") != std::string::npos);
    sh::set_precompiled_directory("");
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(precompiled, a_recorded_entry_tells_whether_this_engine_still_makes_its_key) {
    for (const sh::Stage stage : {sh::Stage::Vertex, sh::Stage::Fragment}) {
        sh::KeyInputs record;
        std::string error, differs;
        JAGE_CHECK(sh::key_inputs(flat(stage == sh::Stage::Vertex ? "vsMain" : "fsMain", stage), record, error));
        const std::vector<std::uint8_t> file = sh::key_inputs_file({record});
        std::vector<sh::KeyInputs> read;
        JAGE_CHECK(sh::read_key_inputs_file({reinterpret_cast<const char*>(file.data()), file.size()}, read) && read.size() == 1 && read[0].key == record.key && read[0].inputs.size() == record.inputs.size());
        JAGE_CHECK(sh::key_versions_current(record, differs) && differs.empty());
        for (const std::string_view name : {"compiler", "pipeline", "profile rules"}) {
            sh::KeyInputs other = record;
            for (sh::KeyInput& in : other.inputs) if (in.name == name) in.value = "of another engine";
            JAGE_CHECK(!sh::key_versions_current(other, differs) && differs.starts_with(std::string(name) + ": of another engine in the pack, "));
        }
    }
    // every input that is the engine's own, whatever the target: one this function does not know would let an old pack pass
    const auto of_the_request = [](std::string_view name) {
        for (const std::string_view plain : {"engine", "entry", "stage", "target", "profile", "debug info", "optimize"}) if (name == plain) return true;
        return name.starts_with("source ") || name.starts_with("define ");
    };
    for (const sh::TargetInfo& target : sh::targets()) {
        sh::CompileRequest req = flat("fsMain", sh::Stage::Fragment);
        req.target = target.target;
        sh::KeyInputs record;
        std::string error, differs;
        JAGE_CHECK(sh::key_inputs(req, record, error) && sh::key_versions_current(record, differs));
        for (std::size_t i = 0; i < record.inputs.size(); ++i) {
            if (of_the_request(record.inputs[i].name)) continue;
            sh::KeyInputs other = record;
            other.inputs[i].value = "of another engine";
            const bool refused = !sh::key_versions_current(other, differs) && differs.starts_with(other.inputs[i].name + ": of another engine in the pack, ");
            if (!refused) std::printf("    %s: another %s passes\n", std::string(target.name).c_str(), other.inputs[i].name.c_str());
            JAGE_CHECK(refused);
        }
        // Bug: a dxil key from before the target's row stood in it passed for a current one, and the updated player missed every shader of the pack.
        const auto row = std::ranges::find(record.inputs, std::string_view("target row"), &sh::KeyInput::name);
        JAGE_CHECK((row != record.inputs.end()) == (target.target == sh::Target::Dxil || target.camera_depth_reversed));
        if (row == record.inputs.end()) continue;
        record.inputs.erase(row);
        JAGE_CHECK(!sh::key_versions_current(record, differs) && differs.starts_with("target row: none in the pack, "));
    }
    std::vector<sh::KeyInputs> none;
    JAGE_CHECK(!sh::read_key_inputs_file("{\"entries\": 3}", none) && none.empty());
}

JAGE_TEST(precompiled, both_android_packs_resolve_the_same_stage_in_their_own_forms) {
    const jage::test::TempDir tmp("request-index-packs", false);
    const auto pack = tmp.child("pack");
    JAGE_CHECK(p::create_directories(pack));
    const auto vs = flat("vsMain", sh::Stage::Vertex);
    auto gl = vs;
    gl.target = sh::Target::GlslEs;
    auto indexed = gl;
    indexed.target = sh::Target::GlslEsIndexed;
    std::string error;
    std::vector<std::uint8_t> bytes;
    const sh::PackedRequest main_rows[] = {{vs, 31}};
    const sh::PackedRequest gl_rows[] = {{gl, 41}, {indexed, 51}};
    const auto path = p::join(pack, sh::kRequestIndexFile);
    JAGE_CHECK(sh::make_request_index(main_rows, bytes, error) && p::write_file(path, bytes));
    JAGE_CHECK(sh::make_request_index(gl_rows, bytes, error) && p::write_file(p::join(pack, "requests-gles.idx"), bytes));
    sh::CompileResult blob;
    blob.ok = true;
    blob.code = {1, 2, 3, 4};
    for (const auto key : {31u, 41u, 51u})
        JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(key) + ".bin"), sh::compiled_entry(blob)));
    const auto old_cache = sh::cache_directory();
    sh::set_cache_directory(tmp.child("user"));
    sh::set_precompiled_directory(pack);
    const auto check = [](const sh::CompileRequest& req, std::uint64_t key) {
        const auto hit = sh::compile(req);
        JAGE_CHECK(hit.ok && hit.from_cache && hit.key == key);
    };
    check(vs, 31);
    check(gl, 41);
    check(indexed, 51);
    JAGE_CHECK(p::remove_file(path));
    sh::set_precompiled_directory(pack);
    JAGE_CHECK(sh::declares_entry(gl.source_path, "vsMain"));
    check(gl, 41);
    sh::set_precompiled_directory("");
    sh::set_cache_directory(old_cache);
}

JAGE_TEST(precompiled, signed_requests_resolve_after_relocation_without_sources_or_user_cache_entries) {
    const jage::test::TempDir tmp("request-index", false);
    const auto pack = tmp.child("pack"), cache = tmp.child("cache");
    const auto library = sh::engine_library_path(), old_cache = sh::cache_directory();
    JAGE_CHECK(p::create_directories(pack) && p::create_directories(cache));
    sh::set_cache_directory(cache);
    sh::set_engine_library_path(tmp.child("build"));
    auto vs = flat("vsMain", sh::Stage::Vertex);
    JAGE_CHECK(p::create_directories(vs.search_paths.front()));
    JAGE_CHECK(p::write_text(vs.source_path, "#include \"part.slang\"\nvoid vsMain() {}\nvoid fsMain<int N>() { called(); return called(); }\n// void absent() {}\n"));
    JAGE_CHECK(p::write_text(p::join(vs.search_paths.front(), "part.slang"), "void anotherEntry() {}\n"));
    auto fs = flat("fsMain<12>", sh::Stage::Fragment);
    fs.defines = {"SUM=1"};
    fs.disabled_warnings = {"30081"};
    fs.target = sh::Target::Metal;
    fs.metal_quad_guard = sh::MetalQuadGuard::Off;
    std::string saved_dependencies;
    const bool had_dependencies = p::get_env("JAGE_SHADER_DEPENDENCIES", saved_dependencies);
    JAGE_CHECK(p::set_env("JAGE_SHADER_DEPENDENCIES", tmp.child("build-dependencies")) && p::create_directories(tmp.child("build-dependencies/gpu")));
    fs.search_paths.push_back(p::join(sh::dependency_library_path(), "gpu"));
    auto generated = vs;
    const auto physical = p::canonical_path(cache);
    JAGE_CHECK(!physical.empty());
    generated.source_path = p::join(physical, "shadergraph/sg_abc.slang");
    generated.search_paths.push_back(p::join(physical, "shadergraph"));
    auto alias = vs;
    alias.source_path = p::join(sh::engine_library_path(), "other/flat.slang");
    JAGE_CHECK(p::create_directories(p::parent_path(alias.source_path)) && p::write_text(alias.source_path, "void vsMain() {}"));
    JAGE_CHECK(p::create_directories(p::parent_path(generated.source_path)) && p::write_text(generated.source_path, "void vsMain() {}"));
    std::vector<sh::PackedRequest> rows{{vs, 21}, {fs, 42}, {generated, 73}, {alias, 21}};
    std::string error;
    std::vector<std::uint8_t> index, again;
    JAGE_CHECK(sh::make_request_index(rows, index, error));
    std::swap(rows[0], rows[2]);
    JAGE_CHECK(sh::make_request_index(rows, again, error) && index == again);
    rows.push_back({vs, 83});
    JAGE_CHECK(!sh::make_request_index(rows, again, error));
    const auto path = p::join(pack, sh::kRequestIndexFile);
    JAGE_CHECK(p::write_file(path, index));
    sh::CompileResult blob;
    blob.ok = true;
    for (const std::uint8_t key : {std::uint8_t{21}, std::uint8_t{42}, std::uint8_t{73}}) {
        blob.code = {key, 2, 3, 7};
        JAGE_CHECK(p::write_file(p::join(pack, sh::key_hex(key) + ".bin"), sh::compiled_entry(blob)));
    }
    sh::set_cache_directory(tmp.child("user"));
    sh::set_engine_library_path(tmp.child("installed"));
    sh::set_precompiled_directory(pack);
    vs = flat("vsMain", sh::Stage::Vertex);
    vs.site = "player.cpp:1";
    fs.source_path = vs.source_path;
    // a shipped player holds no dependency folder, and its request still names one
    JAGE_CHECK(p::set_env("JAGE_SHADER_DEPENDENCIES", tmp.child("installed-dependencies")));
    fs.search_paths = vs.search_paths;
    fs.search_paths.push_back(p::join(sh::dependency_library_path(), "gpu"));
    generated.source_path = p::join(sh::cache_directory(), "shadergraph/sg_abc.slang");
    generated.search_paths = vs.search_paths;  // the build's cache lay in the project, whose requests name the stage's own folder too
    alias.source_path = p::join(sh::engine_library_path(), "other/flat.slang");
    alias.search_paths = vs.search_paths;
    JAGE_CHECK(!p::exists(vs.source_path) && sh::has_request_index());
    JAGE_CHECK(sh::declares_entry(vs.source_path, "vsMain") && !sh::declares_entry(vs.source_path, "absent") && !sh::declares_entry(vs.source_path, "called"));
    const auto absent_before = sh::missing_entry_requests();
    const auto misses_before = sh::cache_misses();
    auto unknown = vs;
    unknown.entry = "absent";
    const auto refused = sh::compile(unknown);
    JAGE_CHECK(!refused.ok && !refused.missing && refused.diagnostics.find("does not exist") != std::string::npos);
    JAGE_CHECK(refused.diagnostics.find(vs.site) != std::string::npos && sh::missing_entry_requests() == absent_before + 1);
    JAGE_CHECK(sh::cache_misses() == misses_before && !p::exists(sh::missing_requests_file()));
    unknown.entry = "anotherEntry";
    JAGE_CHECK(sh::declares_entry(vs.source_path, unknown.entry));
    JAGE_CHECK(sh::answers(vs) && !sh::answers(unknown) && sh::cache_misses() == misses_before && !p::exists(sh::missing_requests_file()));
    const auto no_variant = sh::compile(unknown);
    JAGE_CHECK(no_variant.missing && no_variant.diagnostics.find("request digest") != std::string::npos);
    JAGE_CHECK(sh::missing_entry_requests() == absent_before + 1 && sh::cache_misses() == misses_before + 1);
    const sh::CompileRequest asks[] = {vs, fs, generated, alias};
    const auto hits = sh::compile_stages(asks);
    JAGE_CHECK(hits.size() == 4 && hits[0].key == 21 && hits[1].key == 42 && hits[2].key == 73 && hits[3].key == 21);
    for (const auto& r : hits) JAGE_CHECK(r.ok && r.from_cache && !r.code.empty() && r.code[0] == r.key);
    const auto misses = [&](auto change) {
        auto wrong = fs;
        change(wrong);
        const auto result = sh::compile(wrong);
        return !result.ok && result.missing && !result.from_cache;
    };
    JAGE_CHECK(misses([](auto& r) { r.defines = {"SUM=2"}; }));
    JAGE_CHECK(misses([](auto& r) { r.optimize = false; }));
    JAGE_CHECK(misses([](auto& r) { r.disabled_warnings.clear(); }));
    JAGE_CHECK(misses([](auto& r) { r.search_paths.clear(); }));
    JAGE_CHECK(misses([](auto& r) { r.target = sh::Target::Spirv; }));
    JAGE_CHECK(misses([](auto& r) { r.stage = sh::Stage::Vertex; }));
    JAGE_CHECK(misses([](auto& r) { r.entry = "fsMain<13>"; }));
    JAGE_CHECK(p::create_directories(sh::cache_directory()));
    JAGE_CHECK(p::write_file(p::join(sh::cache_directory(), sh::key_hex(21) + ".bin"), sh::compiled_entry(blob)));
    JAGE_CHECK(p::remove_file(p::join(pack, sh::key_hex(21) + ".bin")));
    JAGE_CHECK(sh::compile(vs).missing);
    const auto gl_path = p::join(pack, sh::kGlesRequestIndexFile);
    const auto invalid = [&](const std::string& file, const char* cause) {
        sh::set_precompiled_directory(pack);
        const auto result = sh::compile(fs);
        return !result.ok && !result.missing && result.diagnostics.find("invalid precompiled shader request index") != std::string::npos &&
               result.diagnostics.find(file) != std::string::npos && result.diagnostics.find(cause) != std::string::npos;
    };
    JAGE_CHECK(p::write_file(gl_path, index));
    JAGE_CHECK(invalid(gl_path, "duplicate"));
    JAGE_CHECK(p::remove_file(gl_path));
    auto duplicate = index;
    if (duplicate.size() >= 64) std::copy_n(duplicate.begin() + 16, 16, duplicate.begin() + 40);
    JAGE_CHECK(p::write_file(path, duplicate) && invalid(path, "duplicate"));
    if (!index.empty()) index.pop_back();
    JAGE_CHECK(p::write_file(path, index));
    JAGE_CHECK(invalid(path, "truncated"));
    if (!index.empty()) index[0] = 0;
    JAGE_CHECK(p::write_file(path, index) && invalid(path, "header"));
    JAGE_CHECK(had_dependencies ? p::set_env("JAGE_SHADER_DEPENDENCIES", saved_dependencies) : p::unset_env("JAGE_SHADER_DEPENDENCIES"));
    sh::set_precompiled_directory("");
    sh::set_engine_library_path(library);
    sh::set_cache_directory(old_cache);
}
