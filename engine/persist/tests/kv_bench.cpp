// Rerunnable benchmark for KvStore v1 vs v2 segmented fold cost, churn, migration, GDPR erase, open and planner memory (manual 33).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/persist/kv.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace {

using namespace jage::persist;
namespace plat = jage::platform;

struct BenchConfig {
    std::string dir;
    std::size_t offline = 2000;
    std::size_t online = 50;
    std::size_t captain_bytes = 37478;
    std::size_t world_count = 256;
    std::size_t world_bytes = 4096;
    std::size_t generations = 40;
    std::size_t fold_every = 8;
    std::size_t churn = 5;
    std::string mode = "both";
    bool map_sizes = false;
};

bool fail(const std::string& message) {
    jage::core::emit(jage::core::Severity::Error, "persist", "jage_kv_bench: " + message);
    return false;
}

std::string make_record(std::size_t bytes, std::uint64_t seed) {
    std::string s = "{\"s\":" + std::to_string(seed) + ",\"p\":\"";
    if (bytes > s.size() + 2) s.append(bytes - s.size() - 2, static_cast<char>('a' + (seed % 26)));
    s += "\"}";
    return s;
}

std::uint64_t dir_store_bytes(const std::string& dir, std::size_t& seg_count) {
    std::vector<plat::FileInfo> files;
    seg_count = 0;
    if (!plat::list_directory(dir, files)) return 0;
    std::uint64_t total = 0;
    for (const plat::FileInfo& f : files) {
        if (f.directory) continue;
        if (f.name == "data.kv" || (f.name.starts_with("seg-") && f.name.ends_with(".kv"))) total += f.size;
        if (f.name.starts_with("seg-") && f.name.ends_with(".kv")) ++seg_count;
    }
    return total;
}

bool dir_holds_token(const std::string& dir, std::string_view needle) {
    std::vector<plat::FileInfo> files;
    if (!plat::list_directory(dir, files)) return false;
    for (const plat::FileInfo& f : files) {
        if (f.directory) continue;
        std::vector<std::uint8_t> b;
        if (!plat::read_file(plat::join(dir, f.name), b)) continue;
        const std::string_view sv(reinterpret_cast<const char*>(b.data()), b.size());
        if (sv.find(needle) != std::string_view::npos) return true;
    }
    return false;
}

void wait_folds(KvStore& s, bool has_writer) {
    while (s.fold_waiting()) {
        if (!has_writer) s.poll_fold();
        plat::sleep_ns(500'000);
    }
}

bool run_writer_fold(KvStore& s, std::string& error) {
    const std::uint64_t before = s.stats().compactions;
    std::atomic<bool> done{false};
    FoldState state = FoldState::None;
    std::string fold_error;
    s.submit_fold([&](FoldState st, const std::string& err) {
        state = st;
        fold_error = err;
        done.store(true);
    });
    while (!done.load()) plat::sleep_ns(500'000);
    if (state != FoldState::Started && state != FoldState::Queued) {
        error = fold_error.empty() ? std::string(fold_state_name(state)) : fold_error;
        return false;
    }
    while (s.fold_waiting() || s.stats().compactions == before) plat::sleep_ns(500'000);
    return true;
}

bool run_steady(const BenchConfig& cfg, bool segmented, bool churn) {
    const std::string label = std::string(segmented ? "v2" : "v1") + (churn ? " churn" : " steady");
    const std::string dir = plat::join(cfg.dir, std::string(segmented ? "v2-" : "v1-") + (churn ? "churn" : "steady"));
    (void)plat::remove_directory(dir);
    std::string error;
    {
        KvOptions seed_o;
        seed_o.sync = true;
        seed_o.segmented = segmented;
        KvStore s;
        if (!s.open(dir, error, seed_o)) return fail("open seed " + label + " failed: " + error);
        KvBatch seed;
        for (std::size_t i = 0; i < cfg.offline + cfg.online; ++i)
            seed.put("character/" + std::to_string(10000 + i), make_record(cfg.captain_bytes, i));
        for (std::size_t i = 0; i < cfg.world_count; ++i)
            seed.put("world/item/" + std::to_string(i), make_record(cfg.world_bytes, i));
        if (!s.commit(seed, error) || !s.compact(error)) return fail("seed " + label + " failed: " + error);
        s.close();
    }

    // Zone configuration: writer thread + background compaction + fsync; threshold set from frame 0 for fixed fold generations.
    const std::size_t fold_every = std::max<std::size_t>(2, cfg.fold_every);
    const std::uint64_t expected_folds = cfg.generations / fold_every;
    KvOptions o;
    o.sync = true;
    o.background_compaction = true;
    o.writer = true;
    o.segmented = segmented;
    o.compact_log_bytes = std::uint64_t{1} << 30;

    KvStore s;
    if (!s.open(dir, error, o)) return fail("open " + label + " failed: " + error);

    double fold_sum_ms = 0.0, fold_max_ms = 0.0;
    double rotate_sum_ms = 0.0, rotate_max_ms = 0.0;
    double plan_sum_ms = 0.0, plan_max_ms = 0.0;
    double write_max_overall_ms = 0.0;
    std::uint64_t folds = 0, sum_written = 0, max_written = 0;
    (void)s.take_write_max();
    const std::size_t total_caps = cfg.offline + cfg.online;
    for (std::size_t g = 0; g < cfg.generations; ++g) {
        KvBatch b;
        const std::size_t base = churn ? (g * cfg.churn) % total_caps : cfg.offline;
        for (std::size_t i = 0; i < cfg.online; ++i) {
            const std::size_t idx = (base + i) % total_caps;
            b.put("character/" + std::to_string(10000 + idx), make_record(cfg.captain_bytes, g * 1000 + i));
        }
        for (std::size_t i = 0; i < cfg.world_count; ++i)
            b.put("world/item/" + std::to_string(i), make_record(cfg.world_bytes, g * 1000 + i));
        const KvStats before = s.stats();
        if (!s.commit(b, error)) return fail("commit " + label + " failed: " + error);
        if (g == 0) {
            const std::uint64_t frame_bytes = s.stats().log_bytes;
            if (frame_bytes == 0) return fail("empty log frame on " + label);
            s.set_compact_log_bytes(frame_bytes * fold_every - frame_bytes / 2);
        }
        const bool expect_fold = ((g + 1) % fold_every) == 0;
        if (expect_fold) {
            while (s.fold_waiting() || (s.stats().compactions == before.compactions && s.stats().failed_compactions == before.failed_compactions))
                plat::sleep_ns(500'000);
            const KvStats st = s.stats();
            if (st.failed_compactions > before.failed_compactions || st.compactions != before.compactions + 1)
                return fail(label + " generation " + std::to_string(g + 1) + " fold count mismatch");
            ++folds;
            const double fold_ms = static_cast<double>(st.last_fold_ns) / 1e6;
            const double rotate_ms = static_cast<double>(st.last_fold_rotate_ns) / 1e6;
            const double plan_ms = static_cast<double>(st.last_fold_plan_ns) / 1e6;
            const double write_max_ms = static_cast<double>(s.take_write_max()) / 1e6;
            fold_sum_ms += fold_ms;
            fold_max_ms = std::max(fold_max_ms, fold_ms);
            rotate_sum_ms += rotate_ms;
            rotate_max_ms = std::max(rotate_max_ms, rotate_ms);
            plan_sum_ms += plan_ms;
            plan_max_ms = std::max(plan_max_ms, plan_ms);
            write_max_overall_ms = std::max(write_max_overall_ms, write_max_ms);
            sum_written += st.last_fold_written_bytes;
            max_written = std::max(max_written, st.last_fold_written_bytes);
            std::printf("%-10s fold %llu/%llu gen=%zu fold_ms=%.2f rotate_ms=%.3f plan_ms=%.3f write_max_ms=%.3f written_bytes=%llu segments=%llu\n",
                        label.c_str(), static_cast<unsigned long long>(folds), static_cast<unsigned long long>(expected_folds),
                        g + 1, fold_ms, rotate_ms, plan_ms, write_max_ms, static_cast<unsigned long long>(st.last_fold_written_bytes),
                        static_cast<unsigned long long>(st.segments));
        } else {
            const KvStats st = s.stats();
            if (s.fold_waiting() || st.compactions != before.compactions)
                return fail(label + " unexpected fold on generation " + std::to_string(g + 1));
        }
    }
    wait_folds(s, true);
    if (folds != expected_folds) return fail(label + " expected " + std::to_string(expected_folds) + " folds, got " + std::to_string(folds));
    const KvStats end_st = s.stats();
    s.close();

    const std::int64_t o0 = plat::monotonic_ns();
    if (!s.open(dir, error, o)) return fail("reopen " + label + " failed: " + error);
    const double open_ms = static_cast<double>(plat::monotonic_ns() - o0) / 1e6;
    std::size_t segs = 0;
    const std::uint64_t disk = dir_store_bytes(dir, segs);
    s.close();
    (void)plat::remove_directory(dir);

    std::printf("%-10s folds=%llu fold_mean_ms=%.2f fold_max_ms=%.2f rotate_mean_ms=%.3f rotate_max_ms=%.3f plan_mean_ms=%.3f plan_max_ms=%.3f write_max_ms=%.3f written_mean_bytes=%llu written_max_bytes=%llu disk_bytes=%llu live_bytes=%llu segments=%zu open_ms=%.2f\n",
                label.c_str(), static_cast<unsigned long long>(folds),
                folds ? fold_sum_ms / static_cast<double>(folds) : 0.0, fold_max_ms,
                folds ? rotate_sum_ms / static_cast<double>(folds) : 0.0, rotate_max_ms,
                folds ? plan_sum_ms / static_cast<double>(folds) : 0.0, plan_max_ms,
                write_max_overall_ms,
                static_cast<unsigned long long>(folds ? sum_written / folds : 0), static_cast<unsigned long long>(max_written),
                static_cast<unsigned long long>(disk), static_cast<unsigned long long>(end_st.value_bytes), segs, open_ms);
    return true;
}

bool run_migration_and_erase(const BenchConfig& cfg) {
    const std::string dir = plat::join(cfg.dir, "v1-to-v2-erase");
    (void)plat::remove_directory(dir);
    std::string error;
    const std::string secret = "ERASE-BENCH-SECRET-CAPTAIN-10042";
    {
        KvOptions o;
        o.sync = true;
        o.segmented = false;
        KvStore s;
        if (!s.open(dir, error, o)) return fail("seed mig open failed: " + error);
        KvBatch seed;
        for (std::size_t i = 0; i < cfg.offline + cfg.online; ++i) {
            std::string val = make_record(cfg.captain_bytes, i);
            if (i == 42) val.replace(20, secret.size(), secret);
            seed.put("character/" + std::to_string(10000 + i), val);
        }
        for (std::size_t i = 0; i < cfg.world_count; ++i)
            seed.put("world/item/" + std::to_string(i), make_record(cfg.world_bytes, i));
        if (!s.commit(seed, error) || !s.compact(error)) return fail("seed mig compact failed: " + error);
        s.close();
    }

    KvOptions o;
    o.sync = true;
    o.segmented = true;
    o.background_compaction = true;
    o.writer = true;
    KvStore s;
    if (!s.open(dir, error, o)) return fail("open mig failed: " + error);
    if (!run_writer_fold(s, error)) return fail("mig fold failed: " + error);
    const KvStats mst = s.stats();
    std::printf("v1->v2 mig fold_ms=%.2f rotate_ms=%.3f plan_ms=%.3f written_bytes=%llu segments=%llu\n",
                static_cast<double>(mst.last_fold_ns) / 1e6, static_cast<double>(mst.last_fold_rotate_ns) / 1e6,
                static_cast<double>(mst.last_fold_plan_ns) / 1e6,
                static_cast<unsigned long long>(mst.last_fold_written_bytes), static_cast<unsigned long long>(mst.segments));

    (void)s.take_write_max();
    if (!s.erase("character/10042", error)) return fail("erase failed: " + error);
    if (!run_writer_fold(s, error)) return fail("erase fold failed: " + error);
    const KvStats est = s.stats();
    const double erase_write_max_ms = static_cast<double>(s.take_write_max()) / 1e6;
    s.close();
    const bool secret_left = dir_holds_token(dir, secret);
    std::printf("v2 erase   fold_ms=%.2f rotate_ms=%.3f plan_ms=%.3f write_max_ms=%.3f written_bytes=%llu segments=%llu purged=%s\n",
                static_cast<double>(est.last_fold_ns) / 1e6, static_cast<double>(est.last_fold_rotate_ns) / 1e6,
                static_cast<double>(est.last_fold_plan_ns) / 1e6, erase_write_max_ms,
                static_cast<unsigned long long>(est.last_fold_written_bytes), static_cast<unsigned long long>(est.segments),
                secret_left ? "NO" : "yes");
    (void)plat::remove_directory(dir);
    if (secret_left) return fail("erased secret still present on disk");
    return true;
}

bool run_map_sizes(const BenchConfig& cfg) {
    for (const std::size_t n : {std::size_t{10000}, std::size_t{100000}, std::size_t{1000000}}) {
        const std::string dir = plat::join(cfg.dir, "map-" + std::to_string(n));
        (void)plat::remove_directory(dir);
        std::string error;
        KvOptions o;
        o.sync = true;
        o.segmented = true;
        o.background_compaction = true;
        o.compact_log_bytes = std::uint64_t{1} << 30;
        KvStore s;
        if (!s.open(dir, error, o)) return fail("map open " + std::to_string(n) + " failed: " + error);
        const std::string val(100, 'x');
        for (std::size_t i = 0; i < n; i += 10000) {
            KvBatch b;
            for (std::size_t j = i; j < std::min(n, i + 10000); ++j) b.put("k/" + std::to_string(j), val);
            if (!s.commit(b, error)) return fail("map seed " + std::to_string(n) + " failed: " + error);
        }
        if (!s.compact(error)) return fail("map compact " + std::to_string(n) + " failed: " + error);
        if (!s.erase("k/42", error)) return fail("map erase " + std::to_string(n) + " failed: " + error);
        const std::int64_t t0 = plat::monotonic_ns();
        const FoldState fs = s.fold_now(error);
        const double start_ms = static_cast<double>(plat::monotonic_ns() - t0) / 1e6;
        if (fs != FoldState::Started) return fail("map fold_now " + std::to_string(n) + " failed: " + error);
        wait_folds(s, false);
        const KvStats st = s.stats();
        s.close();
        (void)plat::remove_directory(dir);
        std::printf("map_sizes  keys=%zu start_ms=%.3f rotate_ms=%.3f plan_ms=%.3f fold_ms=%.2f written_bytes=%llu segments=%llu planner_bytes=%llu\n",
                    n, start_ms, static_cast<double>(st.last_fold_rotate_ns) / 1e6,
                    static_cast<double>(st.last_fold_plan_ns) / 1e6, static_cast<double>(st.last_fold_ns) / 1e6,
                    static_cast<unsigned long long>(st.last_fold_written_bytes), static_cast<unsigned long long>(st.segments),
                    static_cast<unsigned long long>(st.planner_bytes));
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    BenchConfig cfg;
    std::optional<plat::ScopedTempDir> owned_dir;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        auto next = [&](std::size_t& out) { if (i + 1 < argc) out = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10)); };
        if (a == "--dir" && i + 1 < argc) cfg.dir = argv[++i];
        else if (a == "--offline") next(cfg.offline);
        else if (a == "--online") next(cfg.online);
        else if (a == "--captain-bytes") next(cfg.captain_bytes);
        else if (a == "--world-bytes" && i + 1 < argc) {
            const std::size_t total = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
            cfg.world_bytes = std::max<std::size_t>(64, total / cfg.world_count);
        } else if (a == "--generations") next(cfg.generations);
        else if (a == "--fold-every") next(cfg.fold_every);
        else if (a == "--churn") next(cfg.churn);
        else if (a == "--mode" && i + 1 < argc) cfg.mode = argv[++i];
        else if (a == "--map-sizes") cfg.map_sizes = true;
    }
    if (cfg.dir.empty()) {
        owned_dir.emplace("kv-bench", true);
        if (!plat::is_directory(owned_dir->path())) return fail("cannot create temp dir") ? 0 : 1;
        cfg.dir = owned_dir->path();
    } else if (!plat::create_directories(cfg.dir)) {
        return fail("cannot create " + cfg.dir) ? 0 : 1;
    }
    bool ok = true;
    if (ok && (cfg.mode == "v1" || cfg.mode == "both")) ok = run_steady(cfg, false, false);
    if (ok && (cfg.mode == "v2" || cfg.mode == "both")) {
        ok = run_steady(cfg, true, false) && run_steady(cfg, true, true) && run_migration_and_erase(cfg);
    }
    if (ok && cfg.map_sizes) ok = run_map_sizes(cfg);
    if (!owned_dir.has_value()) (void)plat::remove_directory(cfg.dir);
    return ok ? 0 : 1;
}
