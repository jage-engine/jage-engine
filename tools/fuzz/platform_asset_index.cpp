// The APK's asset index (assets/jage-assets.idx, read at the Android start): parse, then every query on what it read.
#include <string>
#include <vector>

#include "android_translate.hpp"
#include "fuzz.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::platform::android::AssetIndex index;
    std::string error;
    if (!index.parse(jage::fuzz::text_of(input), error)) return 0;
    std::vector<jage::platform::FileInfo> list;
    if (!index.list("", list)) return 0;
    for (const jage::platform::FileInfo& f : list) {
        (void)index.has_file(f.name);
        std::vector<jage::platform::FileInfo> below;
        if (f.directory) (void)index.list(f.name, below);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("project.json\nscenes/main.scene\r\nscenes/levels/one.scene\n\nshaders/pack.bin\n"),
            jage::fuzz::bytes_of("a\na/b\n"), jage::fuzz::bytes_of("../escape\n/absolute\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(platform_asset_index, run, seeds);
