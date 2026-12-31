#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;

namespace {

double seconds_since(std::int64_t t0) { return static_cast<double>(p::monotonic_ns() - t0) / 1e9; }

bool build(const sc::Project& project, unsigned workers, const std::string& state, st::BuildResult& r) {
    st::BuildOptions o;
    o.workers = workers;
    o.state = state;
    std::string error;
    const bool ok = st::build_world_index(project, "world", o, r, error);
    if (!ok) std::printf("build: %s\n", error.c_str());
    return ok;
}

}  // namespace

// The large world (its measured distribution), its index equal across worker counts and runs,
// one edited object one changed record, the index at most 256 KiB resident; the sanitizer builds run an 8 x 8 world
JAGE_TEST(acceptance, the_large_world_indexes_the_same_on_every_worker_count) {
    jage::physics::link_physics_components();
    const bool small = jage::test::sanitized();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = small ? 8 : 32;
    spec.cell = 512;
    spec.entities = small ? sc::Distribution{8, 895, 2113, 2113, 18'162} : sc::Distribution{8, 895, 2113, 3513, 290'596};
    spec.colliders = small ? sc::Distribution{4, 504, 1091, 1091, 10'272} : sc::Distribution{4, 504, 1091, 1977, 164'352};
    spec.far_reaching = small ? 14 : 219;
    spec.outliers = small ? 1 : 2;
    const std::uint32_t n = spec.count_x * spec.count_z;
    const jage::test::TempDir folder_tmp_1("streaming-acceptance", false);
    const std::string& folder = folder_tmp_1.path();
    sc::WorldReport report;
    std::string error;
    std::int64_t t0 = p::monotonic_ns();
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    std::printf("acceptance: generated %u chunks, %llu entities in %.2f s\n", n, static_cast<unsigned long long>(spec.entities.total), seconds_since(t0));
    std::uint64_t total = 0;
    for (const std::uint32_t c : report.entities) total += c;
    JAGE_CHECK(total == spec.entities.total);
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));

    // cold builds on 1, 4 and every worker, and every worker once more
    const unsigned all = std::max(1u, p::hardware_threads());
    std::vector<std::uint8_t> reference;
    for (const unsigned workers : {1u, 4u, all, all}) {
        st::BuildResult r;
        JAGE_CHECK(build(project, workers, {}, r));
        JAGE_CHECK(r.chunks == n && r.parsed == n && r.failed == 0 && r.errors() == 0 && r.entities == spec.entities.total && r.shapes == spec.colliders.total);
        JAGE_CHECK(r.outliers == spec.outliers && r.far_reaching == spec.far_reaching);
        if (reference.empty()) reference = r.bytes;
        JAGE_CHECK(r.bytes == reference);
        std::printf("acceptance: cold build on %u workers in %.2f s, %zu bytes, sha256 %s\n", r.workers, r.seconds, r.bytes.size(), jage::core::sha256(r.bytes).hex().c_str());
    }
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::parse(reference, index, error));
    JAGE_CHECK(index.chunk_count() == n && index.portal_count() == 2 * spec.count_x * (spec.count_z - 1));
    JAGE_CHECK(index.resident_bytes() <= 256 * 1024);
    std::printf("acceptance: index %zu bytes, %zu bytes resident, footer %s, %u portals\n", index.file_bytes(), index.resident_bytes(), index.hash().hex().c_str(), index.portal_count());

    // incremental: the state, an unchanged rebuild, then one edited object in the densest chunk
    const std::string state = p::join(folder, "cache/streaming/world/world.jageworld.state");
    st::BuildResult first, unchanged, edited, cold;
    JAGE_CHECK(build(project, all, state, first) && build(project, all, state, unchanged));
    JAGE_CHECK(first.bytes == reference && unchanged.bytes == reference && unchanged.reused == n && unchanged.parsed == 0);
    const auto densest = static_cast<std::uint32_t>(std::max_element(report.entities.begin(), report.entities.end()) - report.entities.begin());
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    const std::string key = sc::WorldGrid{}.key_of(densest % spec.count_x, densest / spec.count_x);
    JAGE_CHECK(chunk.load(scene_dir(project, "world/" + key), issues) && issues.empty());
    sc::Entity* moved = chunk.find(chunk.roots().front());
    jage::core::json::Value* position = moved->components["Transform"].find("position");
    JAGE_CHECK(position != nullptr && position->as_array().size() == 3);
    position->as_array()[1] = jage::core::json::Value(position->as_array()[1].as_double() + 1.0);
    JAGE_CHECK(chunk.save(chunk.directory(), issues));
    JAGE_CHECK(build(project, all, state, edited) && build(project, all, {}, cold));
    JAGE_CHECK(edited.parsed == 1 && edited.reused == n - 1 && edited.bytes == cold.bytes && edited.bytes != reference);
    st::WorldIndex after;
    JAGE_CHECK(st::WorldIndex::parse(edited.bytes, after, error));
    std::uint32_t changed = 0;
    for (std::uint32_t k = 0; k < n; ++k) changed += std::memcmp(&index.record(k), &after.record(k), sizeof(st::ChunkRecord)) != 0 ? 1u : 0u;
    JAGE_CHECK(changed == 1 && std::memcmp(&index.record(densest), &after.record(densest), sizeof(st::ChunkRecord)) != 0);
    std::printf("acceptance: with the state, cold %.2f s, unchanged %.2f s, one edited object in %s %.2f s (%u parsed, %u reused, %u record changed), sha256 after %s\n",
                first.seconds, unchanged.seconds, key.c_str(), edited.seconds, edited.parsed, edited.reused, changed, jage::core::sha256(edited.bytes).hex().c_str());

    // cell_of over a million seeded positions of the world
    std::vector<double> xs(1'000'000), zs(1'000'000);
    const double extent = static_cast<double>(spec.count_x) * spec.cell;
    for (std::uint64_t i = 0; i < xs.size(); ++i) {
        xs[static_cast<std::size_t>(i)] = static_cast<double>(jage::core::xxh64(&i, sizeof i, 7) >> 11) * (1.0 / 9007199254740992.0) * (extent + 1024.0) - 512.0;
        zs[static_cast<std::size_t>(i)] = static_cast<double>(jage::core::xxh64(&i, sizeof i, 8) >> 11) * (1.0 / 9007199254740992.0) * (extent + 1024.0) - 512.0;
    }
    std::uint64_t sum = 0;
    t0 = p::thread_cpu_ns();
    for (int round = 0; round < 5; ++round) for (std::size_t i = 0; i < xs.size(); ++i) sum += index.cell_of(xs[i], zs[i]);
    std::printf("acceptance: cell_of %.2f ns per call over 10^6 positions (thread CPU, 5 rounds, checksum %llu)\n", static_cast<double>(p::thread_cpu_ns() - t0) / 5e6, static_cast<unsigned long long>(sum));
    (void)p::remove_directory(folder);
}
