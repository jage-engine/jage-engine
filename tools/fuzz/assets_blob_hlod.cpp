// The hierarchical LOD proxy of a cell: deserialize_hlod on any bytes returns the proxy mesh or the reason.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/hlod.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::HlodProxy proxy;
    std::string error;
    if (!jage::assets::deserialize_hlod(input, proxy, error)) return 0;
    JAGE_FUZZ_REQUIRE(proxy.indices.size() % 3 == 0);
    for (const std::uint32_t i : proxy.indices) JAGE_FUZZ_REQUIRE(i < proxy.vertices.size());
    const jage::fuzz::Bytes written = jage::assets::serialize_hlod(proxy);
    jage::assets::HlodProxy again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_hlod(written, again, error) && jage::assets::serialize_hlod(again) == written);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::HlodProxy proxy;
    proxy.members = 2;
    proxy.vertices.resize(3);
    proxy.indices = {0, 1, 2};
    return {jage::assets::serialize_hlod(proxy), jage::assets::serialize_hlod(jage::assets::HlodProxy{})};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_hlod, run, seeds);
