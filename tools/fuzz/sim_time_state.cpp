// The time domain's saved state "SFTS": decode_time_state on any bytes returns the pace, scale and stop step or the reason, and a decoded state encodes back to what it read.
#include <string>

#include "fuzz.hpp"
#include "jage/sim/sim.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::sim::TimeState state;
    std::string error;
    if (!jage::sim::decode_time_state(input, state, error)) return 0;
    jage::sim::TimeState again;
    return jage::sim::decode_time_state(jage::sim::encode_time_state(state), again, error) && again == state ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::sim::TimeState state;
    state.paused = true;
    state.scale_num = 3;
    state.scale_den = 2;
    state.stop_at = 100;
    return {jage::sim::encode_time_state(state), jage::sim::encode_time_state(jage::sim::TimeState{})};
}

}  // namespace

JAGE_FUZZ_HARNESS(sim_time_state, run, seeds);
