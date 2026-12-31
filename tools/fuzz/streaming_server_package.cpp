// A chunk's server package (jage streaming package <file> reads any file; a zone reads a build's after its hash check): the decode,
// then what the residency does with a decoded package short of Jolt's restore: drop the saved shapes and commit the rows.
#include <string>

#include "fuzz.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/streaming/package.hpp"
#include "streaming_support.hpp"

namespace st = jage::streaming;

namespace {

bool inside(const void* p, std::size_t bytes, const std::vector<std::uint8_t>& in) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    return bytes == 0 || (b >= in.data() && b + bytes <= in.data() + in.size());
}

int run(std::span<const std::uint8_t> input) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    std::vector<std::uint8_t> bytes = jage::fuzz::streaming_seeds::aligned(input);
    st::ServerPackage view;
    std::string error;
    if (!st::decode_server_package(bytes, view, error)) return 0;
    JAGE_FUZZ_REQUIRE(view.statics.size() == view.header.statics && view.stable.size() == view.header.stable);
    for (const st::StableEntry& e : view.stable) {
        if (e.kind == static_cast<std::uint32_t>(st::StableKind::Row) || e.kind == static_cast<std::uint32_t>(st::StableKind::External)) JAGE_FUZZ_REQUIRE(e.index < view.header.rows);
        if (e.kind == static_cast<std::uint32_t>(st::StableKind::Static)) JAGE_FUZZ_REQUIRE(e.index < view.header.statics);
    }
    // the residency keeps the package without its saved shapes: every view stays inside the kept bytes
    st::drop_saved_shapes(bytes, view);
    JAGE_FUZZ_REQUIRE(inside(view.entities.data(), view.entities.size(), bytes) && inside(view.statics.data(), view.statics.size_bytes(), bytes));
    JAGE_FUZZ_REQUIRE(inside(view.stable.data(), view.stable.size_bytes(), bytes) && inside(view.referrers.data(), view.referrers.size_bytes(), bytes));
    JAGE_FUZZ_REQUIRE(inside(view.heights.data(), view.heights.size_bytes(), bytes) && inside(view.navigation.data(), view.navigation.size(), bytes));
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    if (st::commit_server_package(world, view, rows, error)) JAGE_FUZZ_REQUIRE(rows.size() == view.header.rows);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::streaming_seeds::World w;
    if (!jage::fuzz::streaming_seeds::world("streaming_server_package", w)) return {};
    return jage::fuzz::streaming_seeds::packages("streaming_server_package", w, [&](const std::string& dir, const st::ChunkSlot& slot, jage::fuzz::Bytes& bytes, std::vector<jage::scene::Issue>& issues) {
        st::PackageStats stats;
        return st::bake_server_chunk(w.project, dir, slot, bytes, stats, issues);
    });
}

}  // namespace

JAGE_FUZZ_HARNESS(streaming_server_package, run, seeds);
