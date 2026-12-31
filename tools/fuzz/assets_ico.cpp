// The Windows icon container: read_ico on any bytes returns the entries of its directory or an error.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/app_icon.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<jage::assets::IcoEntry> entries;
    std::string error;
    (void)jage::assets::read_ico(input, entries, error);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_ico, run, nullptr);
