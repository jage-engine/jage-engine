// A chunk's far-field proxy package (jage streaming package <file> reads any file; the player reads a build's after its hash check):
// decode_proxy_package, whose files must lie inside the bytes in the table's order.
#include <string>

#include "fuzz.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/streaming/proxy_package.hpp"

namespace st = jage::streaming;

namespace {

int run(std::span<const std::uint8_t> input) {
    const std::vector<std::uint8_t> bytes(input.begin(), input.end());
    st::ProxyPackage p;
    std::string error;
    if (!st::decode_proxy_package(bytes, p, error)) return 0;
    for (const st::ProxyFile& f : p.files) JAGE_FUZZ_REQUIRE(f.bytes.empty() || (f.bytes.data() >= bytes.data() && f.bytes.data() + f.bytes.size() <= bytes.data() + bytes.size()));
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string folder = jage::platform::join(jage::fuzz::scratch_directory("streaming_proxy_package"), "hlod");
    (void)jage::platform::create_directories(folder);
    const std::string digest = jage::core::sha256(std::string_view("chunk")).hex();
    const std::string index = R"({"format": "jage-hlod-index", "version": 1, "chunk": ")" + digest + R"(", "cells": [{"x": 1, "z": 0, "file": "c1_0.jagehlod"}, {"x": 0, "z": 0, "file": "c0_0.jagehlod"}]})";
    if (!jage::platform::write_text(jage::platform::join(folder, "index.json"), index) || !jage::platform::write_text(jage::platform::join(folder, "c0_0.jagehlod"), "cell zero") ||
        !jage::platform::write_text(jage::platform::join(folder, "c1_0.jagehlod"), "cell one"))
        return {};
    std::vector<std::uint8_t> out;
    st::ProxyFolderState state{};
    std::string error;
    if (!st::pack_proxy_package(folder, 0, 0, jage::core::sha256(std::string_view("chunk")), out, state, error)) return {};
    return {out};
}

}  // namespace

JAGE_FUZZ_HARNESS(streaming_proxy_package, run, seeds);
