// The asset library's index, fetched over http: assets::read_index on any text returns entries or false.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/library.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<jage::assets::IndexEntry> entries;
    (void)jage::assets::read_index(jage::fuzz::text_of(input), entries);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::assets::IndexEntry> entries(2);
    entries[0] = {"rocks", "r1", "CC0-1.0", "a few rocks", "rocks-r1.jagepack", 1234, std::string(64, 'a')};
    entries[1] = {"trees", "r7", "CC-BY-4.0", "trees", "trees-r7.jagepack", 99, std::string(64, 'f')};
    return {jage::fuzz::bytes_of(jage::assets::write_index(entries))};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_library_index, run, seeds);
