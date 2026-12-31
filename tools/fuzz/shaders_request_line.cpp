// The shader compile request line a cache-only build records and jage shader-precompile reads: parse_request_line on any text, and a parsed request writes back a line that parses.
#include "fuzz.hpp"
#include "jage/shaders/compiler.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::shaders::CompileRequest request;
    if (!jage::shaders::parse_request_line(jage::fuzz::text_of(input), request)) return 0;
    jage::shaders::CompileRequest again;
    return jage::shaders::parse_request_line(jage::shaders::request_line(request), again) ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of(jage::shaders::request_line(jage::shaders::CompileRequest{}))}; }

}  // namespace

JAGE_FUZZ_HARNESS(shaders_request_line, run, seeds);
