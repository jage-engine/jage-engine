// The asset library's pack reader: assets::unpack checks the header, every entry's range and hash, and writes into a folder of the harness.
#include <cstdio>
#include <string>

#include "fuzz.hpp"
#include "jage/assets/library.hpp"
#include "jage/platform/file.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace p = jage::platform;
    const std::string dest = p::join(jage::fuzz::scratch_directory("assets_library_pack"), "unpacked");
    jage::assets::PackHeader header;
    std::string error;
    (void)jage::assets::read_pack_header(input, header, error);
    (void)jage::assets::unpack(input, dest, header, error);
    (void)p::remove_directory(dest);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    namespace p = jage::platform;
    const std::string folder = p::join(jage::fuzz::scratch_directory("assets_library_pack"), "seed");
    std::vector<jage::fuzz::Bytes> out;
    if (!p::create_directories(p::join(folder, "sub")) || !p::write_text(p::join(folder, "a.txt"), "first file") || !p::write_text(p::join(folder, "sub/b.bin"), std::string(300, 'b'))) return out;
    jage::fuzz::Bytes pack;
    std::string error;
    if (jage::assets::pack_folder(folder, "seed-pack", "CC0-1.0", "two files", pack, error)) out.push_back(pack);
    else std::fprintf(stderr, "assets_library_pack: the seed folder does not pack: %s\n", error.c_str());
    (void)p::remove_directory(folder);
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_library_pack, run, seeds);
