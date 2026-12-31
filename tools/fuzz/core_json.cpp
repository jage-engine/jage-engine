// The JSON reader under glTF, manifests, chunk indexes, library indexes, saves and records: parse, then write what it read.
#include <string>

#include "fuzz.hpp"
#include "jage/core/json.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    if (jage::core::json::parse(jage::fuzz::text_of(input), v, perr)) (void)jage::core::json::write(v);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(R"({"a":[1,-2.5e-3,true,false,null,"té\n\"x\""],"b":{"c":{}},"d":[],"e":18446744073709551615,"f":-9223372036854775808})"),
            jage::fuzz::bytes_of("[[[[[[[[[[0]]]]]]]]]]"), jage::fuzz::bytes_of(" \"\\ud83d\\ude00\" ")};
}

}  // namespace

JAGE_FUZZ_HARNESS(core_json, run, seeds);
