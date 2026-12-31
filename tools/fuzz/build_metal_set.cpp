// The engine's Metal library set (set.json and its chunk store): build::parse_metal_set on any text returns a set whose every range lies in the
// store it names or the reason, and a library restored from any store bytes is the one its SHA-256 names or an error.
#include <cstdlib>
#include <string>
#include <string_view>

#include "fuzz.hpp"
#include "jage/build/metal_library.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    // the first line is set.json, what follows it the store
    const std::string_view text = jage::fuzz::text_of(input);
    const std::size_t cut = text.find('\n');
    const std::span<const std::uint8_t> store = cut == std::string_view::npos ? std::span<const std::uint8_t>() : input.subspan(cut + 1);
    jage::build::MetalSet set;
    std::string error;
    if (!jage::build::parse_metal_set(text.substr(0, cut), set, error)) return 0;
    for (const auto& [key, library] : set.libraries) {
        for (const jage::core::ChunkRange& r : library.chunks)
            if (r.offset > set.store_bytes || r.size > set.store_bytes - r.offset) std::abort();
        std::vector<std::uint8_t> out;
        if (jage::build::restore_metal_library(set, store, key, out, error) && jage::core::sha256(out) != library.hash) std::abort();
    }
    // what the writer makes of a set reads back as the same set
    jage::build::MetalSet again;
    if (!jage::build::parse_metal_set(jage::build::metal_set_text(set), again, error) || jage::build::metal_set_text(again) != jage::build::metal_set_text(set)) std::abort();
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::build::MetalSet set;
    set.identity = "metal version 1";
    std::vector<std::uint8_t> library(64, 7);
    const std::uint64_t size = library.size();
    library[0] = 'M'; library[1] = 'T'; library[2] = 'L'; library[3] = 'B';
    for (std::size_t i = 0; i < 8; ++i) library[16 + i] = static_cast<std::uint8_t>(size >> (8 * i));
    jage::core::ChunkStore store;
    set.libraries.emplace(std::string(64, 'a'), jage::build::MetalSetLibrary{jage::core::sha256(library), store.add(library)});
    set.store_bytes = store.bytes().size();
    set.store_hash = jage::core::sha256(store.bytes());
    std::string whole = jage::build::metal_set_text(set);
    whole.append(store.bytes().begin(), store.bytes().end());
    return {jage::fuzz::bytes_of(whole), jage::fuzz::bytes_of("{\"format\":\"jage-metal-libraries\",\"version\":1,\"compiler\":\"metal version 1\",\"libraries\":1}\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_metal_set, run, seeds);
