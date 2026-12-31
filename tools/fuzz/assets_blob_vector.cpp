// The vector intermediate (an SVG after parsing): deserialize_vector on any bytes returns the document or false.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/vector.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::VectorDocument doc;
    if (!jage::assets::deserialize_vector(input, doc)) return 0;
    // what the reader accepted, the writer writes in a form the reader accepts again
    const jage::fuzz::Bytes written = jage::assets::serialize_vector(doc);
    jage::assets::VectorDocument again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_vector(written, again) && again.paths.size() == doc.paths.size() && again.layers.size() == doc.layers.size());
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::VectorDocument doc;
    std::string error;
    if (!jage::assets::parse_svg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32"><defs><linearGradient id="g"><stop offset="0" stop-color="#f00"/><stop offset="1" stop-color="#00f"/></linearGradient></defs><path d="M2 2 L30 2 Q30 30 2 30 Z" fill="url(#g)" stroke="#000" stroke-width="2"/><circle cx="16" cy="16" r="5" fill="#0f0" opacity="0.5"/></svg>)svg", doc, error)) return {};
    return {jage::assets::serialize_vector(doc)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_vector, run, seeds);
