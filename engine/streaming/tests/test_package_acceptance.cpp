#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/build/pack.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/package.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace b = jage::build;

namespace {

std::string load_text() {
#if defined(_WIN32)
    return "load n/a";
#else
    double l[3] = {0, 0, 0};
    if (getloadavg(l, 3) != 3) return "load n/a";
    char buf[64];
    std::snprintf(buf, sizeof buf, "load %.1f %.1f %.1f", l[0], l[1], l[2]);
    return buf;
#endif
}

struct BakeAll {
    const sc::Project* project = nullptr;
    const sc::WorldGrid* grid = nullptr;
    std::vector<std::vector<std::uint8_t>>* out = nullptr;
    std::atomic<std::uint32_t> next{0};
    std::atomic<std::uint32_t> failed{0};
};

void bake_all(void* arg) {
    auto& t = *static_cast<BakeAll*>(arg);
    const std::uint32_t n = static_cast<std::uint32_t>(t.out->size());
    for (std::uint32_t k = t.next.fetch_add(1); k < n; k = t.next.fetch_add(1)) {
        const std::uint32_t x = k % t.grid->count_x, z = k / t.grid->count_x;
        st::PackageStats stats;
        std::vector<sc::Issue> issues;
        if (!st::bake_server_chunk(*t.project, scene_dir(*t.project, "world/" + t.grid->key_of(x, z)), *t.grid, x, z, (*t.out)[k], stats, issues)) t.failed.fetch_add(1);
    }
}

// a package through the pack format: written, opened, copied and hashed on the first read
double verified_read_ms(const std::vector<std::uint8_t>& package, const std::string& file, bool& ok) {
    const jage::core::Sha256 hash = jage::core::sha256(package);
    std::vector<b::PackEntry> entries;
    const b::PackageInput in{hash, package, b::Compression::None, nullptr};
    const std::vector<std::uint8_t> pack = b::write_pack(std::span<const b::PackageInput>(&in, 1), b::kMiB, nullptr, entries);
    ok = p::write_file(file, pack);
    double best = 1e30;
    for (int round = 0; ok && round < 5; ++round) {
        b::Pack opened;
        std::string error;
        ok = opened.open(file, error);
        const b::PackEntry* e = ok ? opened.find(hash) : nullptr;
        std::vector<std::uint8_t> got;
        const std::int64_t t0 = p::thread_cpu_ns();
        ok = e != nullptr && opened.read(*e, nullptr, got, error);
        const double ms = static_cast<double>(p::thread_cpu_ns() - t0) / 1e6;
        ok = ok && got == package;
        best = std::min(best, ms);
    }
    return best;
}

}  // namespace

// Every chunk of the large world with a 513 x 513 terrain baked; bytes per chunk; a verified read
// of the largest package; load_baked of the p99 and the largest chunk with every entity carrying simulation state
JAGE_TEST(package_acceptance, the_large_world_bakes_reads_and_commits) {
    jage::physics::link_physics_components();
    const bool small = jage::test::sanitized();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = small ? 8 : 32;
    spec.cell = 512;
    spec.entities = small ? sc::Distribution{8, 895, 2113, 2113, 18'162} : sc::Distribution{8, 895, 2113, 3513, 290'596};
    spec.colliders = small ? sc::Distribution{4, 504, 1091, 1091, 10'272} : sc::Distribution{4, 504, 1091, 1977, 164'352};
    spec.far_reaching = small ? 14 : 219;
    spec.outliers = small ? 1 : 2;
    spec.terrain = small ? 65 : 513;
    const std::uint32_t n = spec.count_x * spec.count_z;
    const jage::test::TempDir folder_tmp_1("streaming-package-acceptance", false);
    const std::string& folder = folder_tmp_1.path();
    sc::WorldReport report;
    std::string error;
    std::int64_t t0 = p::monotonic_ns();
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    std::printf("package acceptance: generated %u chunks, %llu entities, terrain %u x %u in %.2f s, %s\n", n, static_cast<unsigned long long>(spec.entities.total), spec.terrain, spec.terrain,
                static_cast<double>(p::monotonic_ns() - t0) / 1e9, load_text().c_str());
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    sc::WorldGrid grid;
    grid.cell = spec.cell;
    grid.count_x = spec.count_x;
    grid.count_z = spec.count_z;

    // every chunk baked cold on every hardware thread, twice: equal bytes
    std::vector<std::vector<std::uint8_t>> packages(n), again(n);
    const unsigned workers = std::max(1u, p::hardware_threads());
    for (auto* out : {&packages, &again}) {
        BakeAll task;
        task.project = &project;
        task.grid = &grid;
        task.out = out;
        t0 = p::monotonic_ns();
        std::vector<p::ThreadHandle> threads(workers - 1);
        for (p::ThreadHandle& h : threads) JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, p::kJobWorkerStackBytes, &bake_all, &task, h));
        bake_all(&task);
        for (p::ThreadHandle& h : threads) if (h.joinable) p::join_thread(h);
        JAGE_CHECK(task.failed.load() == 0);
        std::printf("package acceptance: baked %u chunks on %u threads in %.2f s, %s\n", n, workers, static_cast<double>(p::monotonic_ns() - t0) / 1e9, load_text().c_str());
    }
    JAGE_CHECK(packages == again);
    std::vector<std::uint64_t> sizes(n), shape_sizes(n);
    std::uint64_t total = 0, rows = 0, statics = 0;
    jage::core::Sha256Stream all, shapes;
    std::uint32_t largest = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        st::ServerPackage pkg;
        JAGE_CHECK(st::decode_server_package(packages[k], pkg, error));
        JAGE_CHECK(pkg.header.rows + pkg.header.statics + pkg.header.dropped == report.entities[k] && pkg.header.samples == spec.terrain);
        sizes[k] = packages[k].size();
        shape_sizes[k] = pkg.shapes.size();
        all.update(std::span<const std::uint8_t>(packages[k]));
        shapes.update(pkg.shapes);
        total += sizes[k];
        rows += pkg.header.rows;
        statics += pkg.header.statics;
        if (sizes[k] > sizes[largest]) largest = k;
    }
    // the saved shapes alone, and the rest without the heightfield section, which a world without terrain does not have
    std::vector<std::uint64_t> bare(n);
    const std::uint64_t terrain_bytes = 64;
    const std::uint64_t heights_bytes = std::uint64_t{spec.terrain} * spec.terrain * 4;
    for (std::uint32_t k = 0; k < n; ++k) bare[k] = sizes[k] - terrain_bytes - shape_sizes[k];
    std::sort(bare.begin(), bare.end());
    std::sort(shape_sizes.begin(), shape_sizes.end());
    std::printf("package acceptance: saved shapes p50 %llu, p99 %llu, max %llu; without them and the heightfield section (%llu bytes) p50 %llu, p99 %llu, max %llu\n",
                static_cast<unsigned long long>(shape_sizes[sc::nearest_rank(50, n)]), static_cast<unsigned long long>(shape_sizes[sc::nearest_rank(99, n)]), static_cast<unsigned long long>(shape_sizes.back()),
                static_cast<unsigned long long>(terrain_bytes), static_cast<unsigned long long>(bare[sc::nearest_rank(50, n)]), static_cast<unsigned long long>(bare[sc::nearest_rank(99, n)]), static_cast<unsigned long long>(bare.back()));
    std::printf("package acceptance: sha256 over every package %s, over every saved block %s\n", all.finish().hex().c_str(), shapes.finish().hex().c_str());
    std::vector<std::uint64_t> sorted = sizes;
    std::sort(sorted.begin(), sorted.end());
    std::printf("package acceptance: bytes per chunk p50 %llu, p99 %llu, max %llu (%s), total %llu, %llu rows, %llu static records; the f32 heights left out: %llu bytes a chunk\n",
                static_cast<unsigned long long>(sorted[sc::nearest_rank(50, n)]), static_cast<unsigned long long>(sorted[sc::nearest_rank(99, n)]), static_cast<unsigned long long>(sorted.back()),
                grid.key_of(largest % spec.count_x, largest / spec.count_x).c_str(), static_cast<unsigned long long>(total), static_cast<unsigned long long>(rows), static_cast<unsigned long long>(statics),
                static_cast<unsigned long long>(heights_bytes));

    // a verified read of the largest package, and of a package the size of the large-world game's largest cell (17.8 MB)
    bool ok = false;
    const double largest_ms = verified_read_ms(packages[largest], p::join(folder, "largest.jagepack"), ok);
    JAGE_CHECK(ok);
    st::ServerPackage decoded;
    t0 = p::thread_cpu_ns();
    JAGE_CHECK(st::decode_server_package(packages[largest], decoded, error));
    const double decode_ms = static_cast<double>(p::thread_cpu_ns() - t0) / 1e6;
    std::vector<std::uint8_t> comparison(small ? 1'780'000 : 17'800'000);
    for (std::size_t i = 0; i < comparison.size(); ++i) comparison[i] = static_cast<std::uint8_t>(jage::core::xxh64(&i, sizeof i, 3));
    const double comparison_ms = verified_read_ms(comparison, p::join(folder, "comparison.jagepack"), ok);
    JAGE_CHECK(ok);
    std::printf("package acceptance: verified read of the largest package (%llu bytes) %.3f ms, decode %.3f ms; of %zu bytes %.3f ms (thread CPU, best of 5), %s\n",
                static_cast<unsigned long long>(sizes[largest]), largest_ms, decode_ms, comparison.size(), comparison_ms, load_text().c_str());

    // load_baked of the p99 and the largest chunk, every entity with a RigidBody, and of the chunks as generated
    const jage::schema::Type* body = jage::schema::find_type("RigidBody");
    JAGE_CHECK(body != nullptr);
    std::vector<std::uint32_t> by_entities(n);
    for (std::uint32_t k = 0; k < n; ++k) by_entities[k] = k;
    std::sort(by_entities.begin(), by_entities.end(), [&](std::uint32_t a, std::uint32_t c) { return report.entities[a] != report.entities[c] ? report.entities[a] < report.entities[c] : a < c; });
    const std::uint32_t p99 = by_entities[sc::nearest_rank(99, n)], max = by_entities.back();
    // the static block of the p99 and the largest chunk with its 513 x 513 terrain, restored from the saved shapes and built from the records
    for (const std::uint32_t k : {p99, max}) {
        st::ServerPackage view;
        JAGE_CHECK(st::decode_server_package(packages[k], view, error));
        std::vector<std::uint8_t> terrain;
        JAGE_CHECK(p::read_file(p::join(scene_dir(project, "world/" + grid.key_of(k % spec.count_x, k / spec.count_x)), "terrain.heights"), terrain));
        st::ServerPackage records_only = view;
        records_only.shapes = {};
        records_only.heights = std::span<const float>(reinterpret_cast<const float*>(terrain.data() + 64), (terrain.size() - 64) / 4);
        double best[2] = {1e30, 1e30};
        std::uint64_t memory = 0;
        for (int round = 0; round < 5; ++round) {
            for (int from = 0; from < 2; ++from) {
                jage::physics::PreparedBlock block;
                bool restored = false;
                const std::int64_t c0 = p::thread_cpu_ns();
                JAGE_CHECK(st::prepare_package_block(from == 0 ? view : records_only, k, block, restored, error) && restored == (from == 0));
                best[from] = std::min(best[from], static_cast<double>(p::thread_cpu_ns() - c0) / 1e6);
                memory = block.shape_bytes();
            }
        }
        std::printf("package acceptance: static block of chunk %s (%u records, terrain %u x %u, %zu saved bytes, %llu bytes of shapes): restored %.3f ms, built %.3f ms (thread CPU, best of 5), %s\n",
                    grid.key_of(k % spec.count_x, k / spec.count_x).c_str(), view.header.statics, view.header.samples, view.header.samples, view.shapes.size(), static_cast<unsigned long long>(memory), best[0], best[1], load_text().c_str());
    }
    for (const std::uint32_t k : {p99, max}) {
        const std::string key = grid.key_of(k % spec.count_x, k / spec.count_x);
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, "world/" + key), issues));
        for (const sc::LocalId id : doc.all()) doc.find(id)->components["RigidBody"] = jage::schema::to_json(*body, body->defaults);
        std::vector<std::uint8_t> stateful;
        st::PackageStats stats;
        JAGE_CHECK(st::bake_server_package(doc, scene_dir(project, "world/" + key), grid, k % spec.count_x, k / spec.count_x, stateful, stats, issues));
        st::ServerPackage pkg;
        JAGE_CHECK(st::decode_server_package(stateful, pkg, error) && pkg.header.rows == report.entities[k]);
        for (const auto* bytes : {&stateful, &packages[k]}) {
            st::ServerPackage view;
            JAGE_CHECK(st::decode_server_package(*bytes, view, error));
            double best = 1e30;
            for (int round = 0; round < 15; ++round) {
                jage::ecs::World world;
                std::vector<jage::ecs::Entity> created;
                const std::int64_t c0 = p::thread_cpu_ns();
                JAGE_CHECK(st::commit_server_package(world, view, created, error));
                best = std::min(best, static_cast<double>(p::thread_cpu_ns() - c0) / 1e6);
                JAGE_CHECK(created.size() == view.header.rows);
            }
            std::printf("package acceptance: commit of chunk %s (%u entities, %s): %u rows, %u static records, %zu bytes, load_baked %.3f ms (thread CPU, best of 15), %s\n", key.c_str(), report.entities[k],
                        bytes == &stateful ? "every entity a RigidBody" : "as generated", view.header.rows, view.header.statics, bytes->size(), best, load_text().c_str());
        }
    }
    (void)p::remove_directory(folder);
}

