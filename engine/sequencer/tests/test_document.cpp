#include "jage/schema/schema.hpp"
#include "jage/sequencer/document.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/test/test.hpp"

namespace sq = jage::sequencer;

JAGE_TEST(document, opening_skips_a_broken_track_but_writing_preserves_it) {
    constexpr auto text = R"({"version":1,"format":"jage-sequence","duration_ns":9007199254740993,"frame_rate":24,
        "tracks":[{"id":2,"type":"action","clips":[{"action":"signal","start_ns":10,"args":{"name":"go"}}]},
                  {"id":1,"type":"bad","user":{"x":7}}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(text, "launch", doc, error));
    JAGE_CHECK(doc.duration_ns() == 9007199254740993LL && doc.issues.size() == 1);
    JAGE_CHECK(doc.tracks.size() == 1 && doc.tracks.front() == 1);
    const std::string saved = sq::write_document(doc);
    JAGE_CHECK(saved.find("user") != std::string::npos);
    sq::Document again;
    JAGE_CHECK(sq::load_document(saved, "launch", again, error));
    JAGE_CHECK(again.issues == doc.issues && sq::write_document(again) == saved);
}

JAGE_TEST(document, the_schema_tags_sequence_assets) {
    const sq::SequenceRef asset{0x1234};
    JAGE_CHECK(asset.id == 0x1234 && sq::SequenceAssetTag::name == "sequence");
}

struct JageSequenceLight { float power = 0, reach = 2; };
JAGE_COMPONENT(JageSequenceLight, 2) { JAGE_FIELD(power); JAGE_FIELD(reach); }
JAGE_MIGRATION(JageSequenceLight, 1)(jage::core::json::Value& fields) {
    if (const auto* old = fields.find("strength")) {
        fields.set("power", *old);
        fields.erase("strength");
    }
    if (fields.find("reach") == nullptr) fields.set("reach", jage::core::json::Value(5.0));  // the older default
}

JAGE_TEST(document, schema_steps_rewrite_parameter_objects_and_field_keys) {
    constexpr auto text = R"({"format":"jage-sequence","version":1,"duration_ns":80,"frame_rate":30,
        "bindings":[{"name":"ship","kind":"scene"}],"tracks":[
        {"id":1,"type":"property","target":"ship","path":"JageSequenceLight.strength","path_version":1,"keys":[{"t":0,"v":15}]},
        {"id":2,"type":"action","clips":[{"action":"light","start_ns":10,"args_type":"JageSequenceLight","args":{"$v":1,"strength":30}}]},
        {"id":3,"type":"property","target":"ship","path":"JageSequenceLight.reach","path_version":1,"keys":[{"t":0,"v":5},{"t":9,"v":7}]}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(text, "launch", doc, error));
    const auto saved = sq::write_document(doc);
    JAGE_CHECK(doc.issues.empty() && saved.find("strength") == std::string::npos);
    JAGE_CHECK(saved.find("JageSequenceLight.power") != std::string::npos && saved.find("\"power\":30") != std::string::npos);
    // the older default a step gives another field is no part of a key, and goes into a whole parameter object
    JAGE_CHECK(doc.tracks.size() == 3 && saved.find("JageSequenceLight.reach") != std::string::npos && saved.find("\"reach\":5") != std::string::npos);
    JAGE_CHECK(sq::load_document(saved, "launch", doc, error) && sq::write_document(doc) == saved);
}

void reader_probe(const sq::TrackFrame&) {}
JAGE_SEQUENCE_TRACK("test.reader", "Test the document reader.", reader_probe);

JAGE_TEST(document, the_reader_accepts_registered_track_types_and_refuses_unregistered_ones) {
    constexpr auto text = R"({"version":1,"format":"jage-sequence","duration_ns":100,"frame_rate":24,
        "tracks":[{"id":1,"type":"test.reader"},{"id":2,"type":"test.missing"},{"id":3,"type":"wait","condition":"custom","name":"go"}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(text, "launch", doc, error));
    JAGE_CHECK(doc.tracks.size() == 2 && doc.issues.size() == 1);
    JAGE_CHECK(doc.issues.front().find("track 2: unknown track type test.missing") != std::string::npos);
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }

JAGE_TEST(document, a_negative_offset_is_an_issue_on_animation_and_nested_clips) {
    constexpr auto text = R"({"version":1,"format":"jage-sequence","duration_ns":100,"frame_rate":24,
        "bindings":[{"name":"hero","kind":"runtime"}],
        "tracks":[{"id":1,"type":"animation","target":"hero","clips":[{"start_ns":0,"end_ns":10,"clip":"0000000000000029","offset_ns":-1}]},
                  {"id":2,"type":"sequence","clips":[{"start_ns":0,"end_ns":10,"sequence":"0000000000000002","offset_ns":-5}]},
                  {"id":3,"type":"animation","target":"hero","clips":[{"start_ns":0,"end_ns":10,"clip":"0000000000000029","offset_ns":5}]}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(text, "split", doc, error));
    JAGE_CHECK(doc.issues.size() == 2 && doc.tracks.size() == 1 && doc.tracks.front() == 2);
    for (const auto& issue : doc.issues) JAGE_CHECK(issue.find("invalid offset_ns") != std::string::npos);
}
