// A chunk's client package (jage streaming package <file> reads any file; the player reads a build's after its hash check): the
// decode, its statics section decoded as the server package it is, and what the client residency does with both short of Jolt's restore.
#include <string>

#include "fuzz.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "streaming_support.hpp"

namespace st = jage::streaming;

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    std::vector<std::uint8_t> bytes = jage::fuzz::streaming_seeds::aligned(input);
    st::ClientPackage view;
    std::string error;
    if (!st::decode_client_package(bytes, view, error)) return 0;
    JAGE_FUZZ_REQUIRE(view.assets.size() == view.header.assets && view.stable.size() == view.header.stable);
    // the statics are the last section: the rows' views end before them
    if (!view.statics.empty()) {
        JAGE_FUZZ_REQUIRE(view.entities.data() + view.entities.size() <= view.statics.data() && reinterpret_cast<const std::uint8_t*>(view.referrers.data() + view.referrers.size()) <= view.statics.data());
        std::vector<std::uint8_t> statics(view.statics.begin(), view.statics.end());
        st::ServerPackage ground;
        if (st::decode_server_package(statics, ground, error)) st::drop_saved_shapes(statics, ground);
    }
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    if (st::commit_client_package(world, view, rows, error)) JAGE_FUZZ_REQUIRE(rows.size() == view.header.rows);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::streaming_seeds::World w;
    if (!jage::fuzz::streaming_seeds::world("streaming_client_package", w)) return {};
    return jage::fuzz::streaming_seeds::packages("streaming_client_package", w, [&](const std::string& dir, const st::ChunkSlot& slot, jage::fuzz::Bytes& bytes, std::vector<jage::scene::Issue>& issues) {
        st::ClientStats stats;
        return st::bake_client_chunk(w.project, dir, slot, bytes, stats, issues);
    });
}

}  // namespace

JAGE_FUZZ_HARNESS(streaming_client_package, run, seeds);
