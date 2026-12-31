// A compiled stage as a player's layout ships it (the splash's stages, which jage build rewrites as Metal libraries): read_stage_entry on any bytes, and a read stage writes back bytes that read as the same stage.
#include "fuzz.hpp"
#include "jage/shaders/compiler.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::shaders::CompileResult stage;
    if (!jage::shaders::read_stage_entry(input, stage)) return 0;
    // what a stage reads as writes back to bytes that read as the same stage
    const std::vector<std::uint8_t> written = jage::shaders::stage_entry(stage);
    jage::shaders::CompileResult again;
    JAGE_FUZZ_REQUIRE(jage::shaders::read_stage_entry(written, again));
    JAGE_FUZZ_REQUIRE(jage::shaders::stage_entry(again) == written);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::shaders::CompileResult stage;
    stage.key = 0x0123456789abcdefull;
    stage.bindings.push_back(jage::shaders::Binding{"gPush", jage::shaders::BindingKind::PushConstant, 0, 0, 1, 32, false});
    stage.code = jage::fuzz::bytes_of("MTLB");
    return {jage::shaders::stage_entry(stage)};
}

}  // namespace

JAGE_FUZZ_HARNESS(shaders_stage_entry, run, seeds);
