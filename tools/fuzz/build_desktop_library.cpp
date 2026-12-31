// A desktop client's library of player.native_libraries (manual 28): the first byte picks the runtime identifier, check_desktop_library reads the rest.
#include <array>
#include <string>
#include <string_view>

#include "fuzz.hpp"
#include "jage/build/build.hpp"

namespace {

constexpr std::array<std::pair<std::string_view, std::string_view>, 6> kTargets{{
    {"osx-arm64", "libplugin.dylib"}, {"osx-x64", "libplugin.dylib"}, {"win-x64", "plugin.dll"},
    {"linux-x64", "libplugin.so"}, {"linux-arm64", "libplugin.so.1"}, {"linux-arm", "libplugin.so"},
}};

int run(std::span<const std::uint8_t> input) {
    if (input.empty()) return 0;
    const auto& [rid, name] = kTargets[input[0] % kTargets.size()];
    std::string error;
    if (!jage::build::check_desktop_library(input.subspan(1), name, rid, error)) JAGE_FUZZ_REQUIRE(!error.empty());
    return 0;
}

void put(jage::fuzz::Bytes& b, std::size_t at, std::uint32_t v, bool big) {
    for (std::size_t i = 0; i < 4; ++i) b[at + i] = static_cast<std::uint8_t>(big ? v >> (24 - 8 * i) : v >> (8 * i));
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::Bytes thin(1 + 32, 0);
    put(thin, 1, 0xFEEDFACFu, false);
    put(thin, 5, 0x0100000Cu, false);
    put(thin, 13, 6, false);
    jage::fuzz::Bytes universal(1 + 64 + 32, 0);
    put(universal, 1, 0xCAFEBABEu, true);
    put(universal, 5, 1, true);
    put(universal, 9, 0x0100000Cu, true);
    put(universal, 17, 64, true);
    put(universal, 21, 32, true);
    std::copy(thin.begin() + 1, thin.end(), universal.begin() + 1 + 64);
    jage::fuzz::Bytes pe(1 + 0x40 + 28, 0);
    pe[0] = 2;
    pe[1] = 'M';
    pe[2] = 'Z';
    put(pe, 1 + 0x3C, 0x40, false);
    put(pe, 1 + 0x40, 0x00004550u, false);
    put(pe, 1 + 0x44, 0x8664u, false);
    put(pe, 1 + 0x56, 0x2000u, false);
    jage::fuzz::Bytes elf(1 + 64, 0);
    elf[0] = 4;
    put(elf, 1, 0x464C457Fu, false);
    elf[5] = 2;
    elf[6] = 1;
    elf[17] = 3;
    elf[19] = 183;
    return {thin, universal, pe, elf};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_desktop_library, run, seeds);
