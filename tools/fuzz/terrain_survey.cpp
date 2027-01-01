// Real-landscape survey readers: GeoTIFF, BigTIFF, XYZ and survey.trees on arbitrary untrusted bytes (manual 42).
#include <cstdint>
#include <span>
#include <vector>

#include "fuzz.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/terrain/survey.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::terrain::fuzz_survey_input(input);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    out.push_back(jage::fuzz::bytes_of("# xyz header\n500000 5600000 120.5\n500001 5600000 121.0\n"));
    const jage::scene::SurveyTree tree{12.5f, 24.0f, 100.0f, 14.0f, 6.0f, 0.9f};
    out.push_back(jage::scene::survey_trees_bytes({&tree, 1}));
    // Minimal classic LE TIFF header with 0 IFD entries and BigTIFF header stub.
    out.push_back({'I', 'I', 42, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    out.push_back({'I', 'I', 43, 0, 8, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(terrain_survey, run, seeds);
