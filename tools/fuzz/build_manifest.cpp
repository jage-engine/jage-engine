// The reader behind a build's signed manifest: the harness signs the input with the development key, so Content::open reaches the JSON.
#include <cstdlib>
#include <span>
#include <string>

#include "fuzz.hpp"
#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace p = jage::platform;
    static const jage::build::SigningKey key = jage::build::SigningKey::development();
    const std::string& dir = jage::fuzz::scratch_directory("build_manifest");
    if (!p::write_file(p::join(dir, "manifest.json"), input) || !p::write_text(p::join(dir, "manifest.sig"), key.sign_hex(input) + "\n")) return 0;
    jage::build::Content content;
    std::string error;
    const bool opened = content.open(dir, key.public_hex(), error);
    // what is left of the start's list is in order, inside its limits and names no byte twice, also where a pack is missing
    const std::span<const jage::build::StartRead> reads = content.start_reads();
    std::uint64_t total = 0;
    bool good = reads.size() <= jage::build::kStartReadsMax;
    for (std::size_t i = 0; i < reads.size(); ++i) {
        total += reads[i].size;
        good = good && reads[i].size != 0 && total <= jage::build::kReadAheadBytes;
        if (i != 0) good = good && (reads[i].pack > reads[i - 1].pack || (reads[i].pack == reads[i - 1].pack && reads[i].offset >= reads[i - 1].offset + reads[i - 1].size));
    }
    if (!good) std::abort();
    if (opened) {
        std::vector<std::uint8_t> bytes;
        (void)content.read("cache/index.json", bytes, error);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string empty_hash = jage::core::sha256(std::string_view()).hex();
    const std::string runtime = jage::core::sha256("runtime/empty.txt\t" + empty_hash + "\n").hex();
    const std::string text = R"({"format":"jage-build","version":)" + std::to_string(jage::build::kManifestVersion) + R"(,"identity":{"build":"b1","sequence":3,"runtime":")" + runtime + R"(","code":")" + empty_hash + R"(","content":")" + empty_hash +
                             R"("},"signing":"development","development":true,"files":[{"path":"runtime/empty.txt","class":"runtime","hash":")" + empty_hash +
                             R"(","size":0}],"packs":[{"name":"a","file":"packs/a.jagepack","size":900,"table":")" + empty_hash + R"("}],"start_reads":[[0,0,100],[0,200,700]],"content":[],"assets":[{"id":"1","path":"a.png"}],"player":{"project":"."}})";
    return {jage::fuzz::bytes_of(text)};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_manifest, run, seeds);
