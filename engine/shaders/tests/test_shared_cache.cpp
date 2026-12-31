// Compiled shaders from another machine (manual 07, "The shared cache"); a store in memory stands for the cache server.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/frame_thread.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shaders/shared_cache.hpp"
#include "jage/test/test.hpp"

namespace sh = jage::shaders;
namespace p = jage::platform;

namespace {
struct MemoryStore final : sh::SharedStore {
    std::mutex mutex;
    std::map<std::string, std::vector<std::uint8_t>> entries;
    bool online = true;
    int asked = 0, written = 0;
    std::vector<std::string> keys;            // asked for, in order
    std::vector<std::uint8_t> every;          // set: the cache entry every key is answered with
    bool answers() override { return online; }
    bool fetch(const jage::core::Sha256& key, const std::atomic<bool>*, std::vector<std::uint8_t>& out) override {
        const std::lock_guard lock(mutex);
        ++asked;
        keys.push_back(key.hex());
        if (!every.empty()) { out = sh::shared_entry(key, every); return true; }
        const auto at = entries.find(key.hex());
        if (at == entries.end()) return false;
        out = at->second;
        return true;
    }
    bool store(const jage::core::Sha256& key, const std::atomic<bool>*, std::span<const std::uint8_t> bytes) override {
        const std::lock_guard lock(mutex);
        ++written;
        entries[key.hex()].assign(bytes.begin(), bytes.end());
        return true;
    }
};

struct Shared {
    MemoryStore store;
    std::string cache = sh::cache_directory();
    sh::SharedStats before = sh::shared_stats();
    Shared() { sh::set_shared_store(&store); }
    ~Shared() { sh::set_shared_store(nullptr); sh::set_cache_directory(cache); }
    // what happened since the last call: taken, not there, damaged, stored
    std::string since() {
        const sh::SharedStats now = sh::shared_stats();
        const std::string text = std::to_string(now.hits - before.hits) + " " + std::to_string(now.misses - before.misses) + " " + std::to_string(now.refused - before.refused) + " " + std::to_string(now.stored - before.stored);
        before = now;
        return text;
    }
};

// A machine: the same shader in a folder of its own, and a shader cache of its own.
struct Machine {
    jage::test::TempDir dir;
    explicit Machine(const char* tag, const char* tint = "0.25") : dir(tag) {
        JAGE_CHECK(p::write_text(dir.child("main.slang"), "import tint;\n#include \"grade.hlsli\"\n[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(tint(), GRADE, 0.5, 1.0); }\n"));
        JAGE_CHECK(p::write_text(dir.child("tint.slang"), std::string("module tint;\npublic float tint() { return ") + tint + "; }\n") && p::write_text(dir.child("grade.hlsli"), "#define GRADE 0.75\n"));
    }
    sh::CompileRequest request(sh::Target target = sh::Target::Spirv) const {
        sh::CompileRequest req;
        req.source_path = dir.child("main.slang");
        req.search_paths = {dir.path()};
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = target;
        return req;
    }
    sh::CompileResult compile(const sh::CompileRequest& req) const {
        sh::set_cache_directory(dir.child("cache"));
        sh::CompileResult r = sh::compile(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        return r;
    }
    sh::CompileResult compile() const { return compile(request()); }
    std::vector<std::uint8_t> entry(const sh::CompileResult& r) const {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(dir.child("cache"), sh::key_hex(r.key) + ".bin"), bytes));
        return bytes;
    }
};
}  // namespace

JAGE_TEST(sharedcache, a_second_machine_takes_the_first_ones_entry_byte_for_byte) {
    Shared shared;
    const Machine first("shared-first"), second("shared-second");
    const sh::CompileResult made = first.compile();
    JAGE_CHECK(made.ok && !made.from_cache && !made.from_shared && shared.since() == "0 1 0 1" && shared.store.written == 1);
    const sh::CompileResult taken = second.compile();
    JAGE_CHECK(taken.ok && taken.from_cache && taken.from_shared && shared.since() == "1 0 0 0" && shared.store.written == 1);
    JAGE_CHECK(taken.key == made.key && taken.code == made.code && !taken.code.empty() && second.entry(taken) == first.entry(made));
    // from then on its own cache answers
    const int asked = shared.store.asked;
    const sh::CompileResult again = second.compile();
    JAGE_CHECK(again.ok && again.from_cache && !again.from_shared && shared.store.asked == asked && shared.since() == "0 0 0 0");
}

// The store gets what this run compiled and checked: nothing while the check waits, nothing of what an earlier run left unchecked.
JAGE_TEST(sharedcache, a_stage_goes_to_the_store_with_its_check_and_one_left_unchecked_never) {
    Shared shared;
    const Machine first("shared-checked"), second("shared-left");
    const auto in_play = [](const Machine& machine) {
        const sh::ChecksFollow checks_follow;
        sh::CompileRequest stage = machine.request(sh::Target::Metal);
        stage.profile = "desktop";
        return machine.compile(stage);
    };
    const sh::CompileResult made = in_play(first);
    JAGE_CHECK(made.ok && !made.from_cache && shared.store.written == 0 && sh::later_checks() == 1);
    while (sh::run_later_checks()) {}
    JAGE_CHECK(shared.store.written == 1);
    shared.store.entries.clear();
    JAGE_CHECK(in_play(second).ok);
    sh::drop_later_checks();
    const sh::CompileResult left = in_play(second);
    JAGE_CHECK(left.ok && left.from_cache && !left.from_shared && left.code == made.code);
    while (sh::run_later_checks()) {}
    JAGE_CHECK(shared.store.written == 1 && shared.store.entries.empty() && second.entry(left) == first.entry(made));
}

JAGE_TEST(sharedcache, a_changed_import_include_target_or_define_asks_for_an_entry_of_its_own) {
    Shared shared;
    const Machine first("shared-first"), edited("shared-edited", "0.125"), other("shared-other"), graded("shared-graded");
    JAGE_CHECK(p::write_text(graded.dir.child("grade.hlsli"), "#define GRADE 0.625\n"));
    const sh::CompileResult made = first.compile();
    JAGE_CHECK(made.ok && shared.since() == "0 1 0 1");
    const sh::CompileResult changed = edited.compile();
    JAGE_CHECK(changed.ok && !changed.from_shared && changed.code != made.code && shared.since() == "0 1 0 1");
    const sh::CompileResult regraded = graded.compile();
    JAGE_CHECK(regraded.ok && !regraded.from_shared && regraded.code != made.code && shared.since() == "0 1 0 1");
    JAGE_CHECK(other.compile(other.request(sh::Target::Metal)).ok && shared.since() == "0 1 0 1");
    sh::CompileRequest defined = other.request();
    defined.defines.push_back("SHARED_CACHE_TEST=1");
    JAGE_CHECK(other.compile(defined).ok && shared.since() == "0 1 0 1");
    JAGE_CHECK(shared.store.entries.size() == 5 && other.compile().from_shared);
}

JAGE_TEST(sharedcache, a_damaged_cut_or_foreign_answer_is_refused_and_nothing_is_written_over_it) {
    Shared shared;
    const Machine first("shared-first"), edited("shared-edited", "0.125");
    const sh::CompileResult made = first.compile();
    const std::string name = shared.store.entries.empty() ? std::string() : shared.store.entries.begin()->first;
    JAGE_CHECK(made.ok && edited.compile().ok && shared.store.entries.size() == 2 && shared.since() == "0 2 0 2");
    if (shared.store.entries.size() != 2) return;
    const std::vector<std::uint8_t> whole = shared.store.entries[name];
    std::vector<std::uint8_t> flipped = whole, foreign;
    flipped.back() ^= 1;
    for (const auto& [key, bytes] : shared.store.entries) if (key != name) foreign = bytes;
    const std::vector<std::uint8_t> bad[] = {flipped, std::vector<std::uint8_t>(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(whole.size() / 2)), foreign, {}};
    for (const std::vector<std::uint8_t>& bytes : bad) {
        shared.store.entries[name] = bytes;
        const Machine machine("shared-refusing");
        const sh::CompileResult r = machine.compile();
        JAGE_CHECK(r.ok && !r.from_cache && !r.from_shared && r.code == made.code && machine.entry(r) == first.entry(made));
        JAGE_CHECK(shared.since() == "0 0 1 0" && shared.store.entries[name] == bytes);
    }
}

JAGE_TEST(sharedcache, a_store_that_is_away_is_not_asked_and_private_code_never_leaves_the_machine) {
    Shared shared;
    const Machine machine("shared-private");
    shared.store.online = false;
    JAGE_CHECK(machine.compile().ok);
    shared.store.online = true;
    sh::CompileRequest debug = machine.request();
    debug.debug_info = true;
    JAGE_CHECK(machine.compile(debug).ok);
    // a platform library's code
    sh::set_platform_library("platform-test", JAGE_SHADER_PLATFORM_LIBRARY);
    sh::CompileRequest ported = machine.request();
    ported.profile = "platform-test";
    JAGE_CHECK(machine.compile(ported).ok);
    sh::set_platform_library("platform-test", {});
    JAGE_CHECK(shared.store.asked == 0 && shared.store.written == 0 && shared.since() == "0 0 0 0");
}

// Bug: the key named neither DXC nor the target table, so a new DXC or another shader model was answered with the old one's code.
JAGE_TEST(sharedcache, the_key_names_the_target_table_and_the_dxc_that_is_loaded) {
    std::vector<std::uint8_t> table;
    std::string text;
    JAGE_CHECK(p::read_text(JAGE_SHADER_TARGETS_FILE, text));
    for (const char c : text) if (c != '\r') table.push_back(static_cast<std::uint8_t>(c));
    const std::string inputs(sh::pipeline_inputs());
    std::printf("    %s\n", inputs.substr(0, inputs.find('\n')).c_str());
    JAGE_CHECK(inputs.contains("shader_targets.inc " + jage::core::sha256(table).hex() + "\n") && inputs.contains("dxc " + std::string(sh::dxc_version()) + "\n"));
#if !defined(_WIN32)
#if defined(__APPLE__)
    constexpr const char* kLibrary = "libdxcompiler.dylib";
#else
    constexpr const char* kLibrary = "libdxcompiler.so";
#endif
    Shared shared;
    const Machine source("shared-dxc-source"), one("shared-dxc-one"), same("shared-dxc-same"), two("shared-dxc-two");
    shared.store.online = false;
    const sh::CompileResult made = source.compile();
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    shared.store.every = source.entry(made);  // the store answers everything, so no compiler loads the stand-in libraries
    shared.store.online = true;
    std::string callers;
    const bool had = p::get_env("JAGE_DXC_DIR", callers);
    const auto ask = [&](const Machine& machine, const char* library) {
        JAGE_CHECK(p::write_text(machine.dir.child(kLibrary), library) && p::set_env("JAGE_DXC_DIR", machine.dir.path()));
        JAGE_CHECK(machine.compile(machine.request(sh::Target::Dxil)).from_shared);
    };
    ask(one, "one build of DXC");
    ask(same, "one build of DXC");
    ask(two, "another build of DXC");
    JAGE_CHECK(had ? p::set_env("JAGE_DXC_DIR", callers) : p::unset_env("JAGE_DXC_DIR"));
    JAGE_CHECK(shared.store.keys.size() == 3 && shared.store.keys[0] == shared.store.keys[1] && shared.store.keys[1] != shared.store.keys[2]);
#endif
}

// Bug: a frame that waited for the cache server was not reported as one that waits.
JAGE_TEST(sharedcache, a_frame_that_waits_for_the_store_is_named) {
    Shared shared;
    const Machine first("shared-frame-first"), second("shared-frame-second");
    JAGE_CHECK(first.compile().ok);
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("test frame");
        JAGE_CHECK(second.compile().from_shared);
    }
    const std::vector<std::string> causes = jage::core::frame_load_waits().causes;
    for (const std::string& c : causes) std::printf("    %s\n", c.c_str());
    jage::core::reset_frame_load_waits();
    JAGE_CHECK(causes.size() == 1 && causes[0].contains("from the cache server"));
}
