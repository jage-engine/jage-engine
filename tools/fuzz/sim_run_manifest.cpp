// The manifest of a recorded simulation run: parse_manifest on any JSON returns the run's seeds, files and hashes or the reason; a parsed manifest writes back the same text.
#include <string>

#include "fuzz.hpp"
#include "jage/sim/run.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::sim::RunManifest manifest;
    std::string error;
    if (!jage::sim::parse_manifest(jage::fuzz::text_of(input), manifest, error)) return 0;
    jage::sim::RunManifest again;
    return jage::sim::parse_manifest(jage::sim::manifest_json(manifest), again, error) && jage::sim::manifest_json(again) == jage::sim::manifest_json(manifest) ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of(jage::sim::manifest_json(jage::sim::RunManifest{}))}; }

}  // namespace

JAGE_FUZZ_HARNESS(sim_run_manifest, run, seeds);
