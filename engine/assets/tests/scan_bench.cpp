// Rerunnable benchmark of the asset database's scans and editor passes on a generated project (manual 10, "Watched folder").
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/assets/source_stamp.hpp"

namespace {

namespace a = jage::assets;
namespace p = jage::platform;
namespace js = jage::core::json;

struct Group { const char* folder; const char* ext; std::size_t count; std::size_t bytes; };
// 6 000 documents, 3 000 textures, 700 models and buffers, 300 audio files: 10 000 files, 10.35 GB
constexpr Group kGroups[] = {{"docs", ".benchdoc", 6000, 8u << 10}, {"textures", ".benchtex", 3000, 2u << 20}, {"models", ".benchmodel", 700, 4u << 20}, {"audio", ".benchaudio", 300, 5u << 20}};

double seconds(std::int64_t ns) { return static_cast<double>(ns) / 1e9; }
double ms(std::int64_t ns) { return static_cast<double>(ns) / 1e6; }

void register_bench_importer() {
    a::Importer imp;
    imp.name = "bench";
    imp.extensions = {".benchdoc", ".benchtex", ".benchmodel", ".benchaudio"};
    imp.kind = a::Kind::Other;
    imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
        const std::uint8_t one = static_cast<std::uint8_t>(in.bytes.empty() ? 0 : in.bytes[0]);
        if (!p::write_file(p::join(in.intermediate_dir, "b"), std::span<const std::uint8_t>(&one, 1))) { out.error = "cannot write"; return; }
        out.files.push_back("b");
    };
    a::register_importer(std::move(imp));
}

bool generate(const std::string& root, double scale, std::size_t divide) {
    if (!p::create_directories(p::join(root, "assets"))) return false;
    (void)p::write_text(p::join(root, "project.json"), "{\"name\": \"scan-bench\"}\n");
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    std::vector<std::uint8_t> buf;
    std::size_t made = 0;
    for (const Group& g : kGroups) {
        const std::string dir = p::join(p::join(root, "assets"), g.folder);
        if (!p::create_directories(dir)) return false;
        const std::size_t count = static_cast<std::size_t>(static_cast<double>(g.count) * scale);
        for (std::size_t i = 0; i < count; ++i) {
            buf.resize(g.bytes / divide);
            for (std::size_t b = 0; b + 8 <= buf.size(); b += 8) {
                state ^= state << 13; state ^= state >> 7; state ^= state << 17;
                std::memcpy(buf.data() + b, &state, 8);
            }
            char name[32];
            std::snprintf(name, sizeof name, "f%05zu", i);
            const std::string file = p::join(dir, std::string(name) + g.ext);
            if (!p::write_file(file, buf)) return false;
            // one day back: a stamp the first read settles
            if (!p::set_modified_time(file, (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000)) return false;
            ++made;
        }
    }
    std::printf("generated %zu files\n", made);
    return true;
}

// The index as an older binary leaves it: version 1, no settled marks.
bool make_version_1(const std::string& root) {
    const std::string file = p::join(p::join(root, "cache"), "index.json");
    std::string text;
    js::Value v;
    js::ParseError err;
    if (!p::read_text(file, text) || !js::parse(text, v, err)) return false;
    js::Object& o = v.as_object();
    for (auto& [k, val] : o) {
        if (k == "version") val = js::Value(1);
        if (k != "records") continue;
        for (js::Value& r : val.as_array()) {
            js::Object& ro = r.as_object();
            std::erase_if(ro, [](const std::pair<std::string, js::Value>& f) { return f.first == "settled"; });
        }
    }
    return p::write_text(file, js::write(v));
}

std::int64_t timed_scan(const std::string& root, bool save, int mode) {
    a::Database db(root);
    if (!db.open()) return -1;
    const std::int64_t t0 = p::monotonic_ns();
    db.scan(mode == 2 ? a::ScanMode::Verify : a::ScanMode::Unsure);
    const std::int64_t t = p::monotonic_ns() - t0;
    std::printf("    sources read %llu, hashed %llu\n", static_cast<unsigned long long>(db.sources_read()), static_cast<unsigned long long>(db.sources_hashed()));
    if (save && !db.save()) return -1;
    return t;
}

void editor_passes(const std::string& root) {
    a::Database db(root);
    if (!db.open()) return;
    std::int64_t total = 0, worst = 0;
    std::size_t passes = 0;
    for (; passes < 2000; ++passes) {
        const std::int64_t t0 = p::monotonic_ns();
        (void)db.poll();
        const std::int64_t t = p::monotonic_ns() - t0;
        total += t;
        worst = std::max(worst, t);
        if (db.unsure_pending().count == 0) { ++passes; break; }
    }
    std::printf("  editor passes over a version 1 index: %zu passes, mean %.1f ms, worst %.1f ms, total %.2f s\n", passes, ms(total / static_cast<std::int64_t>(passes)), ms(worst), seconds(total));
    std::int64_t warm = 0;
    for (int i = 0; i < 5; ++i) {
        const std::int64_t t0 = p::monotonic_ns();
        (void)db.poll();
        warm += p::monotonic_ns() - t0;
    }
    std::printf("  editor pass, nothing changed: mean %.1f ms of 5\n", ms(warm / 5));
}

struct Watched {
    struct Turn { double all = 0, own = 0; };  // milliseconds: the clock's, and the thread's own, which a busy machine does not stretch
    std::vector<Turn> turns;                   // of the window's thread, each of a pass
    double walker = 0, walks = 0;
    std::size_t passes = 0, fresh = 0;
    std::uint64_t held = 0;
};

// The watcher as a window runs it: walks on a job, their passes in turns on this thread, until a walk finds nothing and nothing runs.
Watched watch(a::Database& db, const a::Database::WalkShare& share, std::int64_t budget_ns) {
    struct Look { a::Database::Walk walk; std::int64_t ns = 0; std::atomic<bool> ended{false}; };
    Watched out;
    std::shared_ptr<Look> look;
    const std::size_t before = db.records().size();
    std::size_t raised = 0;
    const auto turn = [&](const auto& take) {
        const std::int64_t t = p::monotonic_ns(), own = p::thread_cpu_ns();
        raised += take();
        out.turns.push_back({ms(p::monotonic_ns() - t), ms(p::thread_cpu_ns() - own)});
        out.held = std::max(out.held, db.queued_bytes());
        (void)db.take_events();
    };
    for (bool rests = false; !rests; p::sleep_ns(1'000'000)) {
        const std::size_t running = db.in_flight();
        if (look != nullptr && look->ended.load(std::memory_order_acquire)) {
            ++out.passes;
            out.walks += ms(look->ns);
            raised = 0;
            const std::shared_ptr<Look> taken = std::exchange(look, nullptr);
            turn([&] { return db.poll(std::move(taken->walk), false, budget_ns); });
            rests = raised == 0 && !db.pass_open() && db.in_flight() == 0 && db.sources_left() == 0;
        } else if (db.pass_open() || (running != 0 && db.imports_ended() >= running)) {
            turn([&] { return db.poll_on(budget_ns); });
        } else if (look == nullptr && !db.imports_full(share)) {
            look = std::make_shared<Look>();
            const std::int64_t t = p::monotonic_ns();
            jage::jobs::JobDesc job;
            job.name = "walk";
            job.subsystem = "assets";
            job.background = true;
            job.fn = [look, walk = db.walker(a::ScanMode::Stamps, share)]() mutable {
                const std::int64_t began = p::monotonic_ns();
                look->walk = walk();
                walk = nullptr;
                look->ns = p::monotonic_ns() - began;
                look->ended.store(true, std::memory_order_release);
            };
            out.walker = std::max(out.walker, ms(p::monotonic_ns() - t));
            jage::jobs::run(std::move(job));
        }
    }
    out.fresh = db.records().size() - before;
    return out;
}

void say(const char* what, Watched w) {
    double sum = 0, own = 0;
    for (const Watched::Turn& t : w.turns) { sum += t.all; own = std::max(own, t.own); }
    std::ranges::sort(w.turns, {}, &Watched::Turn::all);
    std::printf("  %s: %zu passes, %zu new sources; held by queued imports at most %.1f MB\n", what, w.passes, w.fresh, static_cast<double>(w.held) / 1048576.0);
    std::printf("    on the frame: %zu turns, longest %.2f ms (%.2f ms of it the thread's own time, the most of any turn %.2f ms), 99th of 100 %.2f ms, median %.2f ms, sum %.0f ms; walker() longest %.2f ms; walk on its job, mean %.0f ms\n",
                w.turns.size(), w.turns.back().all, w.turns.back().own, own, w.turns[w.turns.size() * 99 / 100].all, w.turns[w.turns.size() / 2].all, sum, w.walker, w.walks / static_cast<double>(std::max<std::size_t>(1, w.passes)));
}

// A project without an index as the editor's watcher reads it, the finished one opened again, and one changed file in that.
int watched(const std::string& root, std::uint64_t opening, const a::Database::WalkShare& share, std::int64_t budget_ns) {
    (void)p::remove_file(p::join(p::join(root, "cache"), "index.json"));
    const auto open = [&](a::Database& db) {
        if (!db.open()) return false;
        const std::int64_t t = p::monotonic_ns();
        (void)db.poll(db.walker(a::ScanMode::Stamps, {.stop = nullptr, .bytes = opening})(), false);
        std::printf("  the opening's pass, on its job: %.0f ms, %zu entries, %zu sources, %zu left\n", ms(p::monotonic_ns() - t), db.manifest().entries().size(), db.records().size(), db.sources_left());
        return true;
    };
    std::string first;
    {
        a::Database db(root);
        if (!open(db)) return 1;
        const std::int64_t t = p::monotonic_ns();
        Watched all = watch(db, share, budget_ns);
        std::printf("  all read and imported after %.1f s: %zu records\n", seconds(p::monotonic_ns() - t), db.records().size());
        say("a project without an index", std::move(all));
        if (!db.save()) return 1;
        for (const a::AssetRecord& r : db.records()) if (r.imported && (first.empty() || r.path < first)) first = r.path;
    }
    a::Database db(root);
    if (!open(db)) return 1;
    say("the finished project, opened again", watch(db, share, budget_ns));
    const std::string file = p::join(p::join(root, "assets"), first);
    std::vector<std::uint8_t> was;
    if (first.empty() || !p::read_file(file, was)) return 1;
    for (int round = 1; round <= 3; ++round) {
        std::vector<std::uint8_t> now = was;
        now.back() = static_cast<std::uint8_t>(now.back() ^ round);
        if (!p::write_file(file, now) || !p::set_modified_time(file, p::wall_ns() - (4 + round) * 3'600'000'000'000)) return 1;
        say(("one changed file, " + first).c_str(), watch(db, share, budget_ns));
    }
    if (!p::write_file(file, was)) return 1;
    return db.save() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc < 2) { std::printf("usage: jage_assets_scan_bench <project dir> [--generate] [--scale <fraction of the files>] [--divide <file size divisor>]\n"
                                       "       ... --watch [--fresh] [--opening <MB>] [--share <MB> <sources>] [--turn <ms>]: the editor's watcher over the project as it stands, without its index\n"); return 2; }
    const std::string root = p::normalize(argv[1]);
    bool gen = false, watches = false, fresh = false;
    std::uint64_t opening = 256;
    a::Database::WalkShare share{.stop = nullptr, .bytes = 64u << 20u, .sources = 1024};
    double turn_ms = 4;
    double scale = 1.0;
    std::size_t divide = 1;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--generate") == 0) gen = true;
        else if (std::strcmp(argv[i], "--scale") == 0 && i + 1 < argc) scale = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--watch") == 0) watches = true;
        else if (std::strcmp(argv[i], "--fresh") == 0) fresh = true;  // without its manifest too
        else if (std::strcmp(argv[i], "--opening") == 0 && i + 1 < argc) opening = static_cast<std::uint64_t>(std::max(0, std::atoi(argv[++i])));
        else if (std::strcmp(argv[i], "--turn") == 0 && i + 1 < argc) turn_ms = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--share") == 0 && i + 2 < argc) { share.bytes = static_cast<std::uint64_t>(std::max(0, std::atoi(argv[++i]))) << 20u; share.sources = static_cast<std::size_t>(std::max(1, std::atoi(argv[++i]))); }
        else if (std::strcmp(argv[i], "--divide") == 0 && i + 1 < argc) divide = std::max<std::size_t>(1, static_cast<std::size_t>(std::atoi(argv[++i])));
    }
    if (gen && !generate(root, scale, divide)) { std::printf("cannot generate the project\n"); return 1; }
    register_bench_importer();
    jage::jobs::start();
    if (watches) {
        if (fresh) (void)p::remove_file(p::join(root, "assets.manifest.json"));
        const int result = watched(root, opening << 20u, share, static_cast<std::int64_t>(turn_ms * 1e6));
        jage::jobs::stop();
        return result;
    }
    (void)p::remove_directory(p::join(root, "cache"));
    (void)p::remove_file(p::join(root, "assets.manifest.json"));
    const std::int64_t cold = timed_scan(root, true, 0);
    std::printf("  cold scan (no index): %.2f s\n", seconds(cold));
    const std::int64_t warm = timed_scan(root, false, 0);
    std::printf("  warm scan: %.3f s\n", seconds(warm));
    if (!make_version_1(root)) std::printf("cannot rewrite the index\n");
    const std::int64_t v1 = timed_scan(root, true, 0);
    std::printf("  first scan with a version 1 index: %.2f s\n", seconds(v1));
    const std::int64_t verify = timed_scan(root, false, 2);
    std::printf("  scan --verify: %.2f s\n", seconds(verify));
    if (!make_version_1(root)) std::printf("cannot rewrite the index\n");
    editor_passes(root);
    jage::jobs::stop();
    return 0;
}
