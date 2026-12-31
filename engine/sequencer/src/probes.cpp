#include "jage/core/probes.hpp"
#include "jage/sequencer/document.hpp"

namespace jage::sequencer {
namespace {

bool round_trip() {
    constexpr auto text = R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
        "tracks":[{"id":1,"type":"action","clips":[{"action":"signal","start_ns":0,"args":{"name":"begin"}}]}]})";
    Document doc;
    std::string error;
    if (!load_document(text, "opening", doc, error) || !doc.issues.empty()) return false;
    const std::string saved = write_document(doc);
    return load_document(saved, "opening", doc, error) && doc.tracks.size() == 1 && write_document(doc) == saved;
}

JAGE_TEST_SCENE_PROBE("document", "sequencer", &round_trip);

}  // namespace
}  // namespace jage::sequencer
