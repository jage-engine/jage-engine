// A captured impostor "JAGEIMC1" (.impcap): deserialize_impostor_capture on any bytes returns the sources' hash and the atlases or false.
#include "fuzz.hpp"
#include "jage/assets/impostor.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::ImpostorCapture capture;
    if (!jage::assets::deserialize_impostor_capture(input, capture)) return 0;
    const jage::assets::ImpostorBlob& blob = capture.blob;
    // whole atlases: RGBA8 albedo, normal and (where there is one) emission, R8 depth, the surface at half the size
    const std::size_t texels = std::size_t{blob.atlas_width} * blob.atlas_height, half = std::size_t{blob.atlas_width / 2} * (blob.atlas_height / 2);
    JAGE_FUZZ_REQUIRE(blob.albedo.size() == texels * 4 && blob.normal.size() == texels * 4 && blob.depth.size() == texels && blob.surface.size() == half * 4 && (blob.emission.empty() || blob.emission.size() == texels * 4));
    jage::assets::ImpostorCapture again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_impostor_capture(jage::assets::serialize_impostor_capture(capture), again));
    JAGE_FUZZ_REQUIRE(again.sources_hash == capture.sources_hash && jage::assets::serialize_impostor(again.blob) == jage::assets::serialize_impostor(blob));
    return 0;
}

jage::assets::ImpostorBlob small_blob() {
    jage::assets::ImpostorBlob blob;
    blob.settings.frames = 2;
    blob.settings.frame_size = 16;
    blob.frame_width = blob.frame_height = 16;
    blob.atlas_width = blob.atlas_height = blob.atlas_size = 32;
    blob.radius = 1.0f;
    blob.albedo.assign(32 * 32 * 4, 0x7F);
    blob.normal = blob.albedo;
    blob.depth.assign(32 * 32, 1);
    blob.surface.assign(16 * 16 * 4, 0x7F);
    return blob;
}
std::vector<jage::fuzz::Bytes> seeds() { return {jage::assets::serialize_impostor_capture({{}, small_blob()})}; }

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_impostor_capture, run, seeds);
