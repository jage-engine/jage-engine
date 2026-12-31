// An installed APK read as a zip (the Android player's libraries and assets): open, then every listing and read of what it found.
#include <memory>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/build/android.hpp"

namespace {

void walk(const jage::build::android::ApkTree& tree, const std::string& dir, int depth) {
    std::vector<jage::platform::FileInfo> list;
    if (depth > 8 || !tree.list(dir, list)) return;
    for (const jage::platform::FileInfo& f : list) {
        const std::string path = dir.empty() ? f.name : dir + "/" + f.name;
        if (f.directory) { walk(tree, path, depth + 1); continue; }
        std::vector<std::uint8_t> bytes;
        (void)tree.read(path, bytes);
        std::uint64_t offset = 0;
        (void)tree.offset_of(path, offset);
    }
}

int run(std::span<const std::uint8_t> input) {
    auto tree = std::make_shared<jage::build::android::ApkTree>();
    std::string error;
    if (!tree->open_bytes(input, "", error)) return 0;
    walk(*tree, "", 0);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::build::android::ZipEntry> entries{{"assets/player.json", jage::fuzz::bytes_of("{\"manifest\": \"manifest.json\"}"), true},
                                                       {"lib/arm64-v8a/libjage_player.so", jage::fuzz::bytes_of("\x7f" "ELF"), false}};
    std::vector<std::uint8_t> zip;
    std::string error;
    (void)jage::build::android::write_zip(entries, zip, error);
    return {jage::fuzz::Bytes(zip.begin(), zip.end()), jage::fuzz::bytes_of("PK\x05\x06")};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_apk_tree, run, seeds);
