// The macOS icon container: read_icns on any bytes, then decode_icns_argb on every entry it returns.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/app_icon.hpp"
#include "jage/assets/image.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<jage::assets::IcnsEntry> entries;
    std::string error;
    if (!jage::assets::read_icns(input, entries, error)) return 0;
    for (const jage::assets::IcnsEntry& e : entries)
        for (const std::uint32_t size : {16u, 32u, 128u}) {
            jage::assets::Image image;
            (void)jage::assets::decode_icns_argb(e.data, size, image, error);
        }
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_icns, run, nullptr);
