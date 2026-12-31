// The world index world.jageworld (jage streaming info, cell, walk and route read any file; a zone and a player read a build's):
// WorldIndex::parse with its footer hash recomputed, so the sections are what the input decides, then the lookups its callers make.
#include <cstring>
#include <string>

#include "fuzz.hpp"
#include "jage/core/sha256.hpp"
#include "jage/streaming/index.hpp"
#include "streaming_support.hpp"

namespace st = jage::streaming;

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> bytes(input.begin(), input.end());
    if (bytes.size() >= st::kHeaderBytes + 32) {
        const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(bytes.data(), bytes.size() - 32));
        std::memcpy(bytes.data() + bytes.size() - 32, footer.bytes.data(), 32);
    }
    st::WorldIndex w;
    std::string error;
    if (!st::WorldIndex::parse(bytes, w, error)) return 0;
    const st::GridLookup& g = w.grid();
    JAGE_FUZZ_REQUIRE(w.grid_chunk_count() == static_cast<std::uint64_t>(g.nx) * static_cast<std::uint64_t>(g.nz) && w.unit_count() >= w.chunk_count());
    for (std::uint32_t c = 0; c < w.chunk_count(); ++c) JAGE_FUZZ_REQUIRE(w.find(w.name(c)) == c);
    for (std::uint32_t u = 0; u < w.unit_count(); ++u) JAGE_FUZZ_REQUIRE(w.find_unit(w.unit_name(u)) == u && w.unit_chunk(u) < w.chunk_count());
    for (std::uint32_t c = 0; c < w.grid_chunk_count(); ++c)
        for (const std::uint32_t o : w.overlay(c)) JAGE_FUZZ_REQUIRE(w.is_graph(o) && o < w.chunk_count());
    // where positions are and what a source there wants
    st::WalkScratch scratch;
    std::vector<st::Reach> reached;
    std::vector<std::uint32_t> wanted;
    const double xs[3] = {g.origin_x - g.cell, g.origin_x + 0.5 * g.cell, g.origin_x + (g.nx - 0.5) * g.cell};
    for (const double x : xs) {
        const st::Place p = w.place_of(x, 0.0, x - g.origin_x + g.origin_z);
        JAGE_FUZZ_REQUIRE(p.chunk == st::kNoChunk || p.chunk < w.chunk_count());
        w.walk(p, 2, scratch, reached);
        for (const st::Reach& r : reached) JAGE_FUZZ_REQUIRE(r.chunk < w.chunk_count());
        w.chunks_wanted(p.x, p.z, 1, wanted);
        for (const std::uint32_t c : wanted) JAGE_FUZZ_REQUIRE(c < w.chunk_count());
    }
    (void)st::index_json(w);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::streaming_seeds::World w;
    if (!jage::fuzz::streaming_seeds::world("streaming_world_index", w)) return {};
    return {w.built.bytes};
}

}  // namespace

JAGE_FUZZ_HARNESS(streaming_world_index, run, seeds);
