// The patch estimator's chunk index (jage patch index, the previous build's index in the patch gate): JSON, then index_from_json.
#include <string>

#include "fuzz.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/json.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    if (!jage::core::json::parse(jage::fuzz::text_of(input), v, perr)) return 0;
    jage::build::ChunkIndex index;
    std::string error;
    if (jage::build::index_from_json(v, index, error)) (void)jage::build::index_json(index);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::build::ChunkIndex index;
    index.chunk = 1 << 20;
    index.platform = "linux";
    index.build_id = std::string(64, 'b');
    jage::build::ChunkedFile f;
    f.path = "runtime/jage";
    f.cls = "runtime";
    f.size = 3 << 20;
    f.hash = jage::core::sha256(std::string_view("file"));
    for (int i = 0; i < 3; ++i) f.chunks.push_back(jage::core::sha256(std::string("chunk") + std::to_string(i)));
    f.weak = {0x0123456789abcdefull, 0, ~std::uint64_t{0}};
    index.files.push_back(f);
    index.content.push_back({"assets/a.png", std::string(64, 'c'), "base", 1000, 4096});
    return {jage::fuzz::bytes_of(jage::core::json::write(jage::build::index_json(index)))};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_chunk_index, run, seeds);
