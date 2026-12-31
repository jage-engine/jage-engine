#include "fuzz.hpp"
#include "jage/sequencer/document.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace sq = jage::sequencer;
    const std::string_view bytes(reinterpret_cast<const char*>(input.data()), input.size());
    sq::Document doc;
    std::string error;
    if (!sq::load_document(bytes, "input", doc, error)) return 0;
    const std::string saved = sq::write_document(doc);
    sq::Document again;
    return sq::load_document(saved, "input", again, error) && sq::write_document(again) == saved && again.tracks == doc.tracks ? 0 : 1;
}

std::vector<std::vector<std::uint8_t>> seeds() {
    return {jage::fuzz::bytes_of(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":24,
        "tracks":[{"id":1,"type":"subtitle","cues":[{"start_ns":0,"end_ns":60,"term":"first"}]}]})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(sequence_document, run, seeds);
